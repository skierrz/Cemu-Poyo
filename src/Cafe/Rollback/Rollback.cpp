#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include "Cafe/Rollback/ReplayKeyframeRing.h"
#include "Cafe/Rollback/RollbackAudioCycleGuard.h"
#include "Cafe/Rollback/RollbackBaseRestorePolicy.h"
#include "Cafe/Rollback/RollbackCow.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "Cafe/Rollback/RollbackNet.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/ForGlory/HighResPacingTimer.h"
#include "Cafe/Online/ForGlory/SubframeSelfTestInjector.h"
#include "Cafe/Online/Smash4/Smash4AudioRollbackCore.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "smash4_online/clip_recorder.h"
#include "smash4_online/replay_format.h"
#endif
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/GraphicPack/GraphicPack2Patches.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteAsyncCommands.h"
#include "Cafe/HW/Latte/Core/LatteTiming.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"
void LatteRenderTarget_ResetLastTvFrame();
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/IOSU/fsa/iosu_fsa.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_IPC.h"
#include "Cafe/OS/libs/coreinit/coreinit_Scheduler.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/OS/libs/gx2/GX2_Command.h"
#include "Cafe/OS/libs/nn_hpad/nn_hpad.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/OS/libs/snd_core/ax_internal.h"
#include "Common/CafeStaticVar.h"
#include "audio/ClipRenderAudioAPI.h"
#include "audio/IAudioAPI.h"
#include "audio/RollbackAudioClockPacer.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/CemuConfig.h"
#include "config/LaunchSettings.h"
#include "input/InputManager.h"
#include "input/api/Controller.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WPADController.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>
#include <zstd.h>

extern uint64 ppcMainThreadDECCycleValue;
extern uint64 ppcMainThreadDECCycleStart;
extern uint64 ppcCyclesSince2000TimerClock;
void LatteTiming_signalVsync();

namespace Rollback
{
	namespace
	{
		constexpr uint64_t kCoreClock = 1'243'125'000ULL;
		constexpr uint64_t kTimerDiv = 20ULL;
		constexpr uint64_t kVsyncPeriodCycles = kCoreClock / 60ULL;           // 20,718,750
		constexpr uint64_t kAxPeriodCycles = (kCoreClock * 3ULL) / 1000ULL;   // 3,729,375
		// Max virtual cycles to suppress AX/DSP ticks within a single resimulated frame.
		// Normal 60 Hz frames reach HandleBoundary() right at the 1st VSync (~16.67 ms);
		// exceeding 1 VSync + 1 AX tick (~19.7 ms) means the guest is blocked waiting on an
		// audio/AX event (e.g. Smash 4's CRIWARE/NUS3 sound stop/fence loop at 0x033EBCC8).
		constexpr uint64_t kResimSkipAxMaxCycles = kVsyncPeriodCycles + kAxPeriodCycles;
		constexpr size_t kPageSize = 4096;
		constexpr size_t kMaxHistoryFrames = 24;

		inline uint64_t NowNs()
		{
			return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		inline uint32_t FoldHash64(uint64_t h) noexcept
		{
			return static_cast<uint32_t>(h ^ (h >> 32));
		}

		struct FrameSnapshot
		{
			uint64_t simFrame = 0;
			uint64_t cowSnapId = 0;
			uint64_t threadEpoch = 0;
			uint64_t alarmEpoch = 0;
			int32_t coreIndex = 0;
			uint64_t virtualCycles = 0;
			uint64_t nextVsyncCycle = 0;
			uint64_t nextAxCycle = 0;
			uint64_t decStart = 0;
			uint64_t decValue = 0;
			uint64_t cyclesSince2000Timer = 0;

			std::shared_ptr<coreinit::RollbackThreadsSnapshot> threadsSnap;
			std::vector<uint8_t> alarmsBlob;
			std::vector<uint8_t> gx2Blob;
			std::vector<uint8_t> tclBlob;
			std::vector<uint8_t> audioBlob;
			std::vector<uint8_t> vpadBlob;
			std::vector<uint8_t> padscoreBlob;
			std::vector<uint8_t> hidBlob;
			std::vector<uint8_t> hpadBlob;
			std::vector<uint8_t> latteTimingBlob;
			std::shared_ptr<H264::RollbackSnapshot> h264Snap;
			std::shared_ptr<iosu::fsa::RollbackSnapshot> fsaSnap;
		};

		struct ActiveAudioExclusionLayout
		{
			Smash4AudioRollback::ExclusionLayout ram;
			std::vector<uint32_t> excludedThreads;
		};

		uint32_t GetAxIstThreadGuestVa() noexcept
		{
			OSThread_t* t = snd_core::AXIst_GetThread();
			if (!t || !MMU_IsInPPCMemorySpace(t))
				return 0u;
			return memory_getVirtualOffsetFromPointer(t);
		}

		ActiveAudioExclusionLayout CollectActiveAudioExclusionLayout()
		{
			ActiveAudioExclusionLayout out{};
			if (!OnlinePlugin::IsRollbackFreeAudioActive())
				return out;

			std::vector<std::pair<uint32_t, uint32_t>> rawPageExcl;
			std::vector<std::pair<uint32_t, uint32_t>> rawSubPage;
			OnlinePlugin::CollectRollbackExcludedAudioRam(rawPageExcl, rawSubPage);
			OnlinePlugin::CollectRollbackExcludedAudioThreads(out.excludedThreads);

			if (void* sndPtr = snd_core::g_sndStaticData.GetAllocationPtr())
			{
				const size_t sndSize = snd_core::g_sndStaticData.GetAllocationSize();
				if (sndSize > 0 && MMU_IsInPPCMemorySpace(sndPtr))
				{
					const uint32_t sndVa = memory_getVirtualOffsetFromPointer(sndPtr);
					const uint64_t sndEnd64 = static_cast<uint64_t>(sndVa) + static_cast<uint64_t>(sndSize);
					if (sndEnd64 <= 0x100000000ULL)
					{
						Smash4AudioRollback::SplitSpanFor4KiBCow(
							sndVa, static_cast<uint32_t>(sndEnd64), rawPageExcl, rawSubPage);
					}
				}
			}

			std::vector<std::pair<uint32_t, uint32_t>> threadStructRanges;
			threadStructRanges.reserve(out.excludedThreads.size());
			for (uint32_t tVa : out.excludedThreads)
			{
				if (tVa == 0u || !memory_isAddressRangeAccessible(tVa, sizeof(OSThread_t)))
					continue;
				threadStructRanges.emplace_back(tVa, tVa + static_cast<uint32_t>(sizeof(OSThread_t)));
				const OSThread_t* t = MEMPTR<OSThread_t>(tVa).GetPtr();
				if (!t)
					continue;
				const uint32_t stackEnd = t->stackEnd.GetMPTR();
				const uint32_t stackBase = t->stackBase.GetMPTR();
				if (stackBase > stackEnd && (stackBase - stackEnd) <= (4u * 1024u * 1024u) &&
				    memory_isAddressRangeAccessible(stackEnd, stackBase - stackEnd))
				{
					Smash4AudioRollback::SplitSpanFor4KiBCow(stackEnd, stackBase, rawPageExcl, rawSubPage);
				}
			}

			out.ram = Smash4AudioRollback::BuildAudioExclusionLayout(rawPageExcl, rawSubPage, threadStructRanges);
			return out;
		}

		void NotifyHostAudioRollbackBurst(uint32_t rollbackFrames)
		{
			std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
			if (g_tvAudio)
				g_tvAudio->NotifyRollbackBurst(rollbackFrames);
			if (g_padAudio)
				g_padAudio->NotifyRollbackBurst(rollbackFrames);
		}

		void NotifyHostAudioDiscontinuity(uint32_t rollbackFrames)
		{
			std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
			if (g_tvAudio)
				g_tvAudio->NotifyDiscontinuity(rollbackFrames);
			if (g_padAudio)
				g_padAudio->NotifyDiscontinuity(rollbackFrames);
		}

		std::atomic<double> g_lastAudioSlowPaceRate{1.0};
		std::atomic<bool> g_lastAudioOnlineRollbackMode{false};

		void SyncHostAudioOnlineRollbackMode(bool active)
		{
			const bool prev = g_lastAudioOnlineRollbackMode.exchange(active, std::memory_order_acq_rel);
			if (prev == active)
				return;
			std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
			if (g_tvAudio)
				g_tvAudio->SetOnlineRollbackMode(active);
			if (g_padAudio)
				g_padAudio->SetOnlineRollbackMode(active);
		}

		void SyncHostAudioSlowPaceRate(double rate)
		{
			const double clamped = (std::isfinite(rate) && rate > 0.0 && rate < AudioLatencyRing::kSlowPaceEngageThreshold)
				? std::clamp(rate, AudioLatencyRing::kMinSlowPaceRate, 1.0)
				: 1.0;
			const double prev = g_lastAudioSlowPaceRate.load(std::memory_order_acquire);
			const bool wasSlow = prev < AudioLatencyRing::kSlowPaceEngageThreshold;
			const bool nowSlow = clamped < AudioLatencyRing::kSlowPaceEngageThreshold;
			if (wasSlow == nowSlow && std::abs(clamped - prev) < 0.002)
				return;
			g_lastAudioSlowPaceRate.store(clamped, std::memory_order_release);
			std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
			if (g_tvAudio)
				g_tvAudio->SetSlowPaceRate(clamped);
			if (g_padAudio)
				g_padAudio->SetSlowPaceRate(clamped);
		}

		bool HostAudioNeedsAdditionalBlocks()
		{
			std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
			return g_tvAudio && g_tvAudio->NeedAdditionalBlocks();
		}

		// Clean replay host-audio mute (mutes at speed != 1x, seeking, or paused without touching snd_core).
		std::mutex g_replayAudioMuteMtx;
		bool g_replayAudioMuted = false;
		sint32 g_replaySavedTvVol = 100;
		sint32 g_replaySavedPadVol = 100;

		void SetReplayHostAudioMuted(bool mute)
		{
			std::lock_guard lk(g_replayAudioMuteMtx);
			if (mute == g_replayAudioMuted)
				return;
			std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
			if (mute)
			{
				if (g_tvAudio)
				{
					g_replaySavedTvVol = g_tvAudio->GetVolume();
					g_tvAudio->SetVolume(0);
					g_tvAudio->NotifyTransitionFade();
				}
				if (g_padAudio)
				{
					g_replaySavedPadVol = g_padAudio->GetVolume();
					g_padAudio->SetVolume(0);
					g_padAudio->NotifyTransitionFade();
				}
				g_replayAudioMuted = true;
			}
			else
			{
				if (g_tvAudio)
				{
					g_tvAudio->SetVolume(g_replaySavedTvVol);
					g_tvAudio->NotifyTransitionFade();
				}
				if (g_padAudio)
				{
					g_padAudio->SetVolume(g_replaySavedPadVol);
					g_padAudio->NotifyTransitionFade();
				}
				g_replayAudioMuted = false;
			}
		}

		void ResetReplayHostAudioMute()
		{
			SetReplayHostAudioMuted(false);
		}

		std::vector<WritableSpan> CollectWritableSpans()
		{
			std::vector<std::pair<uint32_t, uint32_t>> exclusions;
			if (OnlinePlugin::IsRollbackFreeAudioActive())
			{
				const ActiveAudioExclusionLayout audioExcl = CollectActiveAudioExclusionLayout();
				size_t totalAudioExclBytes = 0;
				for (const auto& r : audioExcl.ram.pageExcluded)
				{
					exclusions.push_back(r);
					totalAudioExclBytes += (r.second - r.first);
				}
				if (totalAudioExclBytes > 0)
				{
					cemuLog_log(LogType::Force,
						"[RollbackCow] Excluding rollback-free audio RAM ({} spans, {:.1f} KiB) + preserving {} sub-page spans & {} audio threads",
						audioExcl.ram.pageExcluded.size(), static_cast<double>(totalAudioExclBytes) / 1024.0,
						audioExcl.ram.subPagePreserved.size(), audioExcl.excludedThreads.size());
				}
			}
			uint32_t poolBase = 0;
			uint32_t poolSize = 0;
			if (GX2::GetCommandBufferPoolRange(poolBase, poolSize))
			{
				// Only exclude full interior 4 KiB pages so adjacent heap metadata stays tracked.
				const uint32_t alignedBegin = (poolBase + 4095u) & ~4095u;
				const uint32_t alignedEnd = (poolBase + poolSize) & ~4095u;
				if (alignedEnd > alignedBegin)
				{
					exclusions.emplace_back(alignedBegin, alignedEnd);
					cemuLog_log(LogType::Force, "[RollbackCow] Excluding GX2 command pool [0x{:08x}, 0x{:08x}) ({} KiB) from RAM tracking",
						alignedBegin, alignedEnd, (alignedEnd - alignedBegin) / 1024u);
				}
			}

			// Optional extra excluded ranges: CEMU_ROLLBACK_EXCLUDE_RANGES=0xSTART-0xEND,0xSTART2-0xEND2
			if (const char* exEnv = std::getenv("CEMU_ROLLBACK_EXCLUDE_RANGES"); exEnv && exEnv[0])
			{
				const char* p = exEnv;
				while (*p)
				{
					while (*p == ' ' || *p == ',')
						++p;
					if (!*p)
						break;
					char* end1 = nullptr;
					const unsigned long long rStart = std::strtoull(p, &end1, 0);
					if (!end1 || *end1 != '-')
						break;
					char* end2 = nullptr;
					const unsigned long long rEnd = std::strtoull(end1 + 1, &end2, 0);
					p = end2 ? end2 : (end1 + 1);
					const uint32_t a = (static_cast<uint32_t>(rStart) + 4095u) & ~4095u;
					const uint32_t b = static_cast<uint32_t>(rEnd) & ~4095u;
					if (b > a)
					{
						exclusions.emplace_back(a, b);
						cemuLog_log(LogType::Force, "[RollbackCow] Excluding custom range [0x{:08x}, 0x{:08x}) ({} KiB)",
							a, b, (b - a) / 1024u);
					}
				}
			}

			// Sort & merge overlapping exclusions
			std::sort(exclusions.begin(), exclusions.end());
			std::vector<std::pair<uint32_t, uint32_t>> mergedExcl;
			for (const auto& ex : exclusions)
			{
				if (!mergedExcl.empty() && ex.first <= mergedExcl.back().second)
					mergedExcl.back().second = std::max(mergedExcl.back().second, ex.second);
				else
					mergedExcl.push_back(ex);
			}

			const bool logMmu = (std::getenv("CEMU_COW_HEATMAP_OUT") && std::getenv("CEMU_COW_HEATMAP_OUT")[0]);
			std::vector<WritableSpan> spans;
			for (MMURange* r : memory_getMMURanges())
			{
				if (!r || !r->isMapped())
					continue;
				const auto id = r->areaId;
				if (id == MMU_MEM_AREA_ID::CODE_CAVE)
				{
					// Track only allocated graphic-pack PatchGroup code caves (e.g. .asm mods
					// storing mutable runtime state in a code cave) while keeping host/online
					// scratch caves excluded.
					const uint64_t caveBase = r->getBase();
					const uint64_t caveEnd = caveBase + static_cast<uint64_t>(r->getSize());
					std::vector<CodeCaveRegion> regions;
					for (const auto& gp : GraphicPack2::GetActiveGraphicPacks())
					{
						if (!gp)
							continue;
						for (PatchGroup* pg : gp->GetPatchGroups())
						{
							if (!pg || !pg->isApplied())
								continue;
							const uint64_t pgBase = pg->getCodeCaveBase();
							const uint64_t pgSize = pg->getCodeCaveSize();
							if (pgBase != 0 && pgSize != 0)
								regions.push_back({pgBase, pgSize});
							// Also cover explicit CODE_CAVE PatchEntryInstruction pages (e.g. mods writing
							// directly to 0x018xxxxx without `.origin = codecave`).
							for (PatchEntry* pe : pg->getPatches())
							{
								auto* instr = dynamic_cast<PatchEntryInstruction*>(pe);
								if (!instr)
									continue;
								const uint64_t va = instr->getRelocatedAddr();
								const uint64_t sz = instr->getSize();
								if (sz != 0 && va >= caveBase && va < caveEnd)
									regions.push_back({va, sz});
							}
						}
					}
					uint64_t totalCaveBytes = 0;
					const size_t mergedCount = CollectCodeCaveSpans(caveBase, caveEnd, regions, mergedExcl, spans, &totalCaveBytes);
					if (mergedCount > 0)
					{
						cemuLog_log(LogType::Force, "[RollbackCow] Tracking {} graphic-pack PatchGroup CODE_CAVE span(s) ({} KiB)",
							mergedCount, totalCaveBytes / 1024u);
					}
					continue;
				}
				if (id == MMU_MEM_AREA_ID::CODE_MAIN ||
					id == MMU_MEM_AREA_ID::CODE_TRAMPOLINE ||
					id == MMU_MEM_AREA_ID::CODE_LOW0 ||
					id == MMU_MEM_AREA_ID::IOSU_PRIVATE)
					continue;
				uint64_t cur = r->getBase();
				const uint64_t end = cur + static_cast<uint64_t>(r->getSize());
				if (logMmu)
				{
					cemuLog_log(LogType::Force, "[RollbackMMU] area={} [0x{:08x}, 0x{:09x}) ({} KiB)",
						static_cast<int>(id), static_cast<uint32_t>(cur), end, r->getSize() / 1024u);
				}
				for (const auto& ex : mergedExcl)
				{
					if (static_cast<uint64_t>(ex.second) <= cur)
						continue;
					if (static_cast<uint64_t>(ex.first) >= end)
						break;
					if (static_cast<uint64_t>(ex.first) > cur)
						spans.push_back({static_cast<uint32_t>(cur), static_cast<uint32_t>(static_cast<uint64_t>(ex.first) - cur)});
					cur = std::max<uint64_t>(cur, ex.second);
				}
				if (cur < end)
					spans.push_back({static_cast<uint32_t>(cur), static_cast<uint32_t>(end - cur)});
			}
			return spans;
		}

		// Global rollback state (only mutated on OSSched[core=0] thread)
		std::atomic<bool> g_active{false};
		std::atomic<bool> g_sessionRunning{false};
		std::atomic<bool> g_resimulating{false};
		std::atomic<bool> g_pendingBoundary{false};
		std::atomic<uint64_t> g_virtualCycles{0};
		uint64_t g_nextVsyncCycle = 0;
		uint64_t g_nextAxCycle = 0;
		uint64_t g_lastAllowedAxCycle = 0;
		RollbackAudioClockPacer g_audioClockPacer;
		ExcludedAudioThreadGuard g_excludedAudioThreadGuard;

		void SyncExcludedAudioThreadsCache()
		{
			if (!OnlinePlugin::IsRollbackFreeAudioActive())
			{
				g_excludedAudioThreadGuard.Clear();
				return;
			}
			std::vector<uint32_t> vas;
			OnlinePlugin::CollectRollbackExcludedAudioThreads(vas);
			if (const uint32_t axVa = GetAxIstThreadGuestVa(); axVa != 0u)
				vas.push_back(axVa);
			g_excludedAudioThreadGuard.SetExcludedThreads(vas);
		}

		void ClearExcludedAudioThreadsCache() noexcept
		{
			g_excludedAudioThreadGuard.Clear();
		}
		uint64_t g_resimFrameStartCycle = 0;
		bool g_resimAxFallbackLoggedThisFrame = false;
		uint64_t g_resimAxFallbackCount = 0;
		uint64_t g_simFrame = 0;
		uint64_t g_bootSwapCount = 0;
		std::atomic<uint64_t> g_simFrameAtomic{0};
		std::atomic<uint64_t> g_lastMatchRamHashAtomic{0};
		std::atomic<uint64_t> g_bootSwapCountAtomic{0};
		std::mutex g_boundaryCvMtx;
		std::condition_variable g_boundaryCv;
		bool g_harnessPaused = false;
		std::atomic<bool> g_boundaryShuttingDown{ false };
		uint64_t g_harnessStepFrames = 0;
		uint64_t g_prevRenderedHostMarker = 0;
		int64_t g_activeLiveFrameDueNs = 0LL;
		int64_t g_activeLiveCpuThrottleSlackNs = 0LL;

		CowTracker g_cow;
		BaseRamSnapshot g_baseRam;
		FrameSnapshot g_baseHle;
		bool g_gameplayLocalMatch = false;
		std::atomic<bool> g_gameplayLocalMatchAtomic{ false };
		std::deque<FrameSnapshot> g_history;
		std::vector<FrameSnapshot> g_freeSnapshots;
		std::vector<FrameSnapshot> g_deferredRecycle;

		FrameSnapshot TakeSnapshotSlot()
		{
			if (!g_freeSnapshots.empty())
			{
				FrameSnapshot s = std::move(g_freeSnapshots.back());
				g_freeSnapshots.pop_back();
				return s;
			}
			return FrameSnapshot{};
		}

		void RecycleSnapshotSlot(FrameSnapshot&& s)
		{
			s.threadsSnap.reset();
			s.h264Snap.reset();
			s.fsaSnap.reset();
			g_freeSnapshots.push_back(std::move(s));
		}

		void DrainDeferredRecycle()
		{
			while (!g_deferredRecycle.empty())
			{
				RecycleSnapshotSlot(std::move(g_deferredRecycle.back()));
				g_deferredRecycle.pop_back();
			}
		}

		void ClearHistory()
		{
			DrainDeferredRecycle();
			while (!g_history.empty())
			{
				RecycleSnapshotSlot(std::move(g_history.back()));
				g_history.pop_back();
			}
		}

		void TrimHistory()
		{
			DrainDeferredRecycle();
			bool dropped = false;
			while (g_history.size() > kMaxHistoryFrames)
			{
				RecycleSnapshotSlot(std::move(g_history.front()));
				g_history.pop_front();
				g_cow.DropOldest();
				dropped = true;
			}
			if (dropped && !g_history.empty())
			{
				const uint64_t pruneThreadEpoch = g_history.front().threadEpoch;
				const uint64_t pruneAlarmEpoch = g_history.front().alarmEpoch;
				const uint64_t pinnedBaseThreadEpoch = g_baseRam.IsValid() ? g_baseHle.threadEpoch : 0;
				const uint64_t pinnedBaseAlarmEpoch = g_baseRam.IsValid() ? g_baseHle.alarmEpoch : 0;
				coreinit::Rollback_PruneThreads(pruneThreadEpoch, pinnedBaseThreadEpoch);
				coreinit::Rollback_PruneAlarms(pruneAlarmEpoch, pinnedBaseAlarmEpoch);
			}
		}

		// BrawlOnline / GekkoNet networked rollback state
		RollbackNet g_net;
		std::vector<GekkoAdvanceOp> g_netOps;
		size_t g_netOpCursor = 0;
		GekkoAdvanceOp g_activeNetOp{};
		bool g_hasActiveNetOp = false;
		uint32_t g_activeNetRollbackDepth = 0u;
		bool g_netFinishedLogged = false;

		struct ReplayRingEntry
		{
			bool valid = false;
			uint32_t frame = 0;
			uint8_t activeSlotMask = 0;
			uint8_t gcSlotMask = 0;
			PadInput inputs[kMaxReplaySlots]{};
			GameCube::PadStatus gcInputs[kMaxReplaySlots]{};
			uint32_t checksum = 0;
		};
		std::array<ReplayRingEntry, 128> g_replayRing{};
		uint64_t g_replayCommittedNext = 0;
		uint64_t g_replayMaxSavedFrame = 0;
		bool g_replayHaveSaved = false;

		uint64_t FrameSnapshotApproxBytes(const FrameSnapshot& hle) noexcept
		{
			return hle.alarmsBlob.capacity() +
			       hle.gx2Blob.capacity() +
			       hle.audioBlob.capacity() +
			       hle.vpadBlob.capacity() +
			       hle.padscoreBlob.capacity() +
			       hle.hidBlob.capacity() +
			       hle.hpadBlob.capacity() +
			       hle.latteTimingBlob.capacity() +
			       hle.tclBlob.capacity() +
			       coreinit::Rollback_GetThreadsSnapshotBytes(hle.threadsSnap);
		}

		void LogReplayKeyframeError(const char* msg)
		{
			cemuLog_log(LogType::Force, "{}", msg ? msg : "[Smash4Replay] Keyframe error");
		}

		using ReplayKeyframeRing = ReplayKeyframeRingT<FrameSnapshot, &FrameSnapshotApproxBytes>;

		enum class ReplayCtrlCmdKind : uint8_t
		{
			TogglePause,
			SetPaused,
			StepForward,
			StepBackward,
			SetSpeed,
			SeekToFrame,
			SeekRelative,
			SetPlaybackStop,
			StartRenderSegment,
			RequestExit,
		};

		struct ReplayCtrlCmd
		{
			ReplayCtrlCmdKind kind = ReplayCtrlCmdKind::TogglePause;
			bool boolArg = false;
			int32_t intArg = 0;
			int32_t intArg2 = -1;
			float floatArg = 1.0f;
		};

		std::mutex g_replayPlayMtx;
		std::condition_variable g_replayCtrlCv;
		bool g_replayPlaybackActive = false;
		std::atomic<bool> g_replayPlaybackActiveAtomic{ false };
		std::atomic<uint8_t> g_replayPlaybackPortsMaskAtomic{ 0u };
		std::atomic<uint8_t> g_replayPlaybackGcMaskAtomic{ 0u };
		std::atomic<bool> g_spectatePlaybackActiveAtomic{ false };
		std::atomic<uint8_t> g_spectatePlaybackPortsMaskAtomic{ 0u };
		std::atomic<uint8_t> g_spectatePlaybackGcMaskAtomic{ 0u };
		std::atomic<bool (*)(int32_t, GameCube::PadStatus&) noexcept> g_spectateTryGetGcInputAtomic{ nullptr };
		std::atomic<bool (*)(int32_t, PadInput&) noexcept> g_spectateTryGetPadInputAtomic{ nullptr };
		std::atomic<float> g_spectateTargetSpeedAtomic{ 1.0f };
		std::atomic<bool> g_spectateFastForwardAtomic{ false };
		std::atomic<bool> g_spectateSkipPresentAtomic{ false };
		std::atomic<bool> g_spectateResetPacerAtomic{ true };
		std::atomic<uint64_t> g_spectateLastPacedNs{ 0 };
		HighResPacingTimer g_spectatePacingTimer;
		bool g_gameplayLocalJustEngaged = false;
		uint8_t g_replayPlaybackPortsMask = 0;
		uint8_t g_replayPlaybackGcMask = 0;
		std::vector<ReplayPlaybackFrame> g_replayPlaybackFrames;
		ReplayPlaybackOptions g_replayPlaybackOpts{};
		uint32_t g_replayPlaybackMismatches = 0;
		bool g_replayPaused = false;
		bool g_replayPausedBeforeSeek = false;
		bool g_replaySeeking = false;
		bool g_replayReachedEnd = false;
		bool g_replayExitRequested = false;
		int32_t g_replaySeekTargetFrame = 0;
		int32_t g_replaySeekFromFrame = -1;
		int32_t g_replayPlaybackStopFrame = -1;
		bool g_replayRenderSegmentOpen = false;
		std::atomic<bool> g_replayRenderSegmentDoneAtomic{ false };
		std::atomic<bool> g_replayPendingMatchSwitchAtomic{ false };
		std::atomic<uint64_t> g_replayRenderAudioTickAtomic{ 0 };
		std::atomic<void (*)()> g_replayHostTickCb{ nullptr };
		std::mutex g_replayRenderTickMtx;
		std::deque<uint64_t> g_replayRenderVideoTickQueue;
		int32_t g_replayPendingSteps = 0;
		float g_replaySpeed = 1.0f;
		uint64_t g_replayLastPacedNs = 0;
		uint64_t g_replayLastSeekRepaintNs = 0;
		std::deque<ReplayCtrlCmd> g_replayCtrlQueue;
		ReplayKeyframeRing g_replayKeyframes{ &LogReplayKeyframeError };
#if defined(ENABLE_4GLORY_PLUGIN)
		smash4_online::ReplayCursor g_replayCursor;
#endif
		// Zero-alloc per-match CPU/wall/resim perf telemetry (mutated on g_idleLoopFiber[0],
		// snapshotted once on match end under g_matchPerfMtx for thread-safe post-match read).
		std::mutex g_matchPerfMtx;
		MatchPerfAccumulator g_matchPerf{};
		MatchPerfTelemetry g_lastMatchPerf{};
		std::atomic<bool> g_matchPerfArmed{ false };
		std::atomic<bool> g_matchPerfSpeculativePaused{ false };
		std::atomic<bool> g_hasLastMatchPerf{ false };
		std::atomic<bool> g_parallelCore2AudioActive{ false };

		// Self-test / fuzzer state machine (CEMU_ROLLBACK_TEST=1 or CEMU_ROLLBACK_FUZZ=1)
		enum class TestPhase : uint8_t
		{
			Off,
			WaitingStart,
			RunA,          // 8 frames baseline -> capture hashes + ref pages
			RunBVerify,    // Restore S0, re-run 8 frames identical inputs -> assert bit-exact
			RunCDiverge,   // Restore S0, re-run 8 frames divergent inputs -> assert different & stable
			StressLoop,    // Continuous 4-frame rollback every 12 frames for 30 rollbacks
			FuzzLoop,      // Randomized multi-depth + chained rollback soak & bit-exactness fuzzer
			Done,
		};

		struct FuzzState
		{
			bool enabled = false;
			bool noRollback = false;
			bool verify = true;
			uint64_t targetFrames = 1200;
			uint64_t rngState = 0x534D41534834ULL;
			uint32_t maxDepth = 8;
			uint32_t chainPct = 25;
			uint64_t nextRollbackFrame = 24;

			// Active rollback tracking
			bool inRollback = false;
			uint64_t rbOriginFrame = 0;
			uint64_t rbStartNs = 0;
			uint32_t rbDepth = 0;
			bool rbWillChain = false;
			uint64_t rbChainTriggerFrame = 0;
			uint32_t rbChainTargetDepth = 0;
			uint64_t refRamHash = 0;
			uint64_t refIncHash = 0;
			uint64_t refThrHash = 0;
			uint64_t refVcyc = 0;
			uint32_t refGpChk = 0;
			uint64_t gpVerifyPassed = 0;
			uint64_t gpVerifyFailed = 0;
			std::unordered_map<uint32_t, std::vector<uint8_t>> refPages;

			// Stats
			uint64_t totalRollbacks = 0;
			uint64_t chainedRollbacks = 0;
			uint64_t verifyPassed = 0;
			uint64_t verifyFailed = 0;
			uint64_t incHashMismatches = 0;
			uint64_t depthCounts[16]{};
			std::vector<double> depthResimMs[16];
			std::vector<uint64_t> checkpoints;

			uint64_t NextRng() noexcept
			{
				uint64_t x = rngState;
				x ^= x >> 12;
				x ^= x << 25;
				x ^= x >> 27;
				rngState = x;
				return x * 2685821657736338717ULL;
			}
		};

		struct TestState
		{
			TestPhase phase = TestPhase::Off;
			uint64_t startBootFrame = 3450;
			uint64_t baseSimFrame = 0;
			uint64_t hashRamA = 0;
			uint64_t hashThrA = 0;
			uint64_t hashRamA1 = 0;
			uint64_t hashThrA1 = 0;
			uint64_t vcycA1 = 0;
			std::unordered_map<uint32_t, std::vector<uint8_t>> refPagesA;
			std::unordered_map<uint32_t, std::vector<uint8_t>> refPagesA1;
			uint64_t resimTargetFrame = 0;
			uint64_t stressFramesDone = 0;
			uint64_t stressRollbacksDone = 0;
			bool divergeInput = false;

			std::vector<double> saveMs;
			std::vector<double> saveCowMs;
			std::vector<double> saveHleMs;
			std::vector<double> restoreMs;
			std::vector<double> restoreCowMs;
			std::vector<double> restoreHleMs;
			std::vector<double> resim4Ms;
			std::vector<double> resimFrameMs[4];
			std::vector<double> render1GpuWaitMs;
			std::vector<double> preRestoreGpuWaitMs;
			uint64_t compiledAtStressStart = 0;
			std::vector<size_t> dirtyPages;
			std::vector<size_t> bytesLogged;
			std::vector<uint32_t> faults;
			uint64_t resimStartNs = 0;
			uint64_t resimPrevFrameNs = 0;
			uint32_t resimFrameIdx = 0;
			double lastGpuWaitMs = 0.0;
		};

		TestState g_test;
		FuzzState g_fuzz;

		void InitConfigOnce()
		{
			static bool inited = false;
			if (inited)
				return;
			inited = true;
			if (g_net.InitFromEnv())
				return;
			const char* fuzzEnv = std::getenv("CEMU_ROLLBACK_FUZZ");
			if (fuzzEnv && fuzzEnv[0] != '\0' && fuzzEnv[0] != '0')
			{
				g_fuzz.enabled = true;
				g_test.phase = TestPhase::WaitingStart;
				if (const char* sf = std::getenv("CEMU_ROLLBACK_START_FRAME"); sf && *sf)
					g_test.startBootFrame = std::strtoull(sf, nullptr, 10);
				if (const char* ff = std::getenv("CEMU_ROLLBACK_FUZZ_FRAMES"); ff && *ff)
					g_fuzz.targetFrames = std::strtoull(ff, nullptr, 10);
				if (const char* sd = std::getenv("CEMU_ROLLBACK_FUZZ_SEED"); sd && *sd)
				{
					const uint64_t s = std::strtoull(sd, nullptr, 0);
					if (s != 0)
						g_fuzz.rngState = s;
				}
				if (const char* md = std::getenv("CEMU_ROLLBACK_FUZZ_MAX_DEPTH"); md && *md)
					g_fuzz.maxDepth = static_cast<uint32_t>(std::clamp(std::atoi(md), 1, 15));
				if (const char* cp = std::getenv("CEMU_ROLLBACK_FUZZ_CHAIN_PCT"); cp && *cp)
					g_fuzz.chainPct = static_cast<uint32_t>(std::clamp(std::atoi(cp), 0, 100));
				if (const char* vf = std::getenv("CEMU_ROLLBACK_FUZZ_VERIFY"); vf && vf[0] == '0')
					g_fuzz.verify = false;
				if (const char* nr = std::getenv("CEMU_ROLLBACK_FUZZ_NO_ROLLBACK"); nr && nr[0] && nr[0] != '0')
					g_fuzz.noRollback = true;
				if (const char* ck = std::getenv("CEMU_ROLLBACK_CHECKPOINT_FRAMES"); ck && *ck)
				{
					const char* p = ck;
					while (*p)
					{
						char* end = nullptr;
						const unsigned long long f = std::strtoull(p, &end, 10);
						if (end != p)
							g_fuzz.checkpoints.push_back(static_cast<uint64_t>(f));
						if (!end || *end == '\0')
							break;
						p = end + 1;
					}
				}
				return;
			}
			const char* testEnv = std::getenv("CEMU_ROLLBACK_TEST");
			if (testEnv && testEnv[0] != '\0' && testEnv[0] != '0')
			{
				g_test.phase = TestPhase::WaitingStart;
				if (const char* sf = std::getenv("CEMU_ROLLBACK_START_FRAME"); sf && *sf)
					g_test.startBootFrame = std::strtoull(sf, nullptr, 10);
			}
		}

		uint32_t ConvertProButtonsToVpad(uint32_t p) noexcept
		{
			uint32_t v = 0;
			if (p & 0x0010u) v |= 0x8000u; // A
			if (p & 0x0040u) v |= 0x4000u; // B
			if (p & 0x0008u) v |= 0x2000u; // X
			if (p & 0x0020u) v |= 0x1000u; // Y
			if (p & 0x2000u) v |= 0x0020u; // L
			if (p & 0x0200u) v |= 0x0010u; // R
			if (p & 0x0080u) v |= 0x0080u; // ZL
			if (p & 0x0004u) v |= 0x0040u; // ZR
			if (p & 0x0400u) v |= 0x0008u; // PLUS
			if (p & 0x1000u) v |= 0x0004u; // MINUS
			if (p & 0x0001u) v |= 0x0200u; // UP
			if (p & 0x4000u) v |= 0x0100u; // DOWN
			if (p & 0x0002u) v |= 0x0800u; // LEFT
			if (p & 0x8000u) v |= 0x0400u; // RIGHT
			return v;
		}

		uint32_t ConvertWiimoteButtonsToVpad(uint32_t w, uint8_t devType) noexcept
		{
			const bool isFreestyle = (devType == kWAPDevFreestyle || devType == kWAPDevMPLSFreeStyle);
			uint32_t v = 0u;
			if (isFreestyle)
			{
				if (w & kWPADButton_A)     v |= 0x8000u; // A
				if (w & kWPADButton_B)     v |= 0x4000u; // B
				if (w & kWPADButton_C)     v |= 0x2000u; // X
				if (w & kWPADButton_2)     v |= 0x1000u; // Y
				if (w & kWPADButton_Z)     v |= 0x0020u; // L
				if (w & kWPADButton_1)     v |= 0x0040u; // ZR
				if (w & kWPADButton_Plus)  v |= 0x0008u; // PLUS
				if (w & kWPADButton_Minus) v |= 0x0004u; // MINUS
				if (w & kWPADButton_Up)    v |= 0x0200u; // UP
				if (w & kWPADButton_Down)  v |= 0x0100u; // DOWN
				if (w & kWPADButton_Left)  v |= 0x0800u; // LEFT
				if (w & kWPADButton_Right) v |= 0x0400u; // RIGHT
			}
			else
			{
				if (w & kWPADButton_2)     v |= 0x8000u; // A
				if (w & kWPADButton_1)     v |= 0x4000u; // B
				if (w & kWPADButton_B)     v |= 0x0020u; // L
				if (w & kWPADButton_A)     v |= 0x0040u; // ZR
				if (w & kWPADButton_Plus)  v |= 0x0008u; // PLUS
				if (w & kWPADButton_Minus) v |= 0x0004u; // MINUS
				if (w & kWPADButton_Right) v |= 0x0200u; // UP
				if (w & kWPADButton_Left)  v |= 0x0100u; // DOWN
				if (w & kWPADButton_Up)    v |= 0x0800u; // LEFT
				if (w & kWPADButton_Down)  v |= 0x0400u; // RIGHT
			}
			return v;
		}

		std::atomic<int> g_liveDelayOverride{ -1 };
		std::atomic<uint32_t> g_activeLocalKpadChannel{ 0u };
		std::atomic<int64_t> g_lastNonGcReconnectMs{ 0 };

		bool HasConnectedLocalController(EmulatedController& ctrl, bool allowThrottledReconnect)
		{
			bool anyReconnectable = false;
			for (const auto& dev : ctrl.get_controllers())
			{
				if (!dev)
					continue;
				if (dev->is_connected())
					return true;
				const InputAPI::Type api = dev->api();
				if (api == InputAPI::SDLController ||
				    api == InputAPI::XInput ||
				    api == InputAPI::DirectInput ||
				    api == InputAPI::Wiimote)
				{
					anyReconnectable = true;
				}
			}
			if (allowThrottledReconnect && anyReconnectable)
			{
				const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count();
				int64_t prevMs = g_lastNonGcReconnectMs.load(std::memory_order_relaxed);
				if ((nowMs - prevMs) >= 500 &&
				    g_lastNonGcReconnectMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_acq_rel))
				{
					for (const auto& dev : ctrl.get_controllers())
					{
						if (!dev || dev->is_connected())
							continue;
						const InputAPI::Type api = dev->api();
						if (api == InputAPI::SDLController ||
						    api == InputAPI::XInput ||
						    api == InputAPI::DirectInput ||
						    api == InputAPI::Wiimote)
						{
							if (dev->connect() && dev->is_connected())
								return true;
						}
					}
				}
			}
			return false;
		}

		std::mutex g_nonGcPadMonotonicMtx;
		PadMonotonicTracker<PadInput, 1> g_nonGcPadMonotonic{};

		void ResetNonGcPadMonotonicHistory() noexcept
		{
			std::scoped_lock lk(g_nonGcPadMonotonicMtx);
			g_nonGcPadMonotonic.Reset();
		}

		bool SampleLiveNonGcMappedPad(OnlinePlugin::LocalPadSource activeSrc, PadInput& out)
		{
			if (auto& sfRt = GetSubframeSelfTestRuntime();
			    sfRt.armed.load(std::memory_order_acquire) &&
			    sfRt.activeMode.load(std::memory_order_acquire) == static_cast<uint8_t>(SubframeSelfTestMode::Mapped1000Hz)) [[unlikely]]
			{
				VirtualMappedSubframeState mp{};
				if (sfRt.core.TryReadLatestMapped(mp))
				{
					out.buttons = mp.vpadButtons;
					out.lx = mp.lx;
					out.ly = mp.ly;
					out.rx = mp.rx;
					out.ry = mp.ry;
					return true;
				}
			}
			auto sampleVpad = [&](bool requireConnected) -> bool {
				auto& im = InputManager::instance();
				for (size_t ch = 0u; ch < InputManager::kMaxVPADControllers; ++ch)
				{
					const auto controller = im.get_vpad_controller(ch);
					if (!controller)
						continue;
					if (requireConnected && !HasConnectedLocalController(*controller, /*allowThrottledReconnect=*/true))
						continue;
					VPADStatus_t st{};
					BtnRepeat dummyRepeat{};
					controller->VPADRead(st, dummyRepeat);
					out.buttons = static_cast<uint32_t>(st.hold) & 0xFFFFu;
					out.lx = static_cast<float>(st.leftStick.x);
					out.ly = static_cast<float>(st.leftStick.y);
					out.rx = static_cast<float>(st.rightStick.x);
					out.ry = static_cast<float>(st.rightStick.y);
					return true;
				}
				return false;
			};
			auto sampleWpadChannel = [&](size_t ch, bool requireConnected) -> bool {
				const auto controller = InputManager::instance().get_wpad_controller(ch);
				if (!controller)
					return false;
				if (requireConnected && !HasConnectedLocalController(*controller, /*allowThrottledReconnect=*/true))
					return false;
				KPADStatus_t ks{};
				const uint8_t effDevType = NormalizeKpadDevTypeForTitle(
					static_cast<uint8_t>(controller->get_device_type()), false);
				ks.devType = effDevType;
				ks.data_format = static_cast<uint8>(controller->get_data_format());
				BtnRepeat dummyRepeat{};
				controller->KPADRead(ks, dummyRepeat);
				if (effDevType == kWAPDevClassic)
				{
					out.buttons = ConvertProButtonsToVpad(ks.ex_status.cl.hold);
					out.lx = static_cast<float>(ks.ex_status.cl.lstick.x);
					out.ly = static_cast<float>(ks.ex_status.cl.lstick.y);
					out.rx = static_cast<float>(ks.ex_status.cl.rstick.x);
					out.ry = static_cast<float>(ks.ex_status.cl.rstick.y);
				}
				else if (effDevType == kWAPDevFreestyle)
				{
					const uint32_t rawHold = static_cast<uint32_t>(ks.hold);
					out.buttons = ConvertWiimoteButtonsToVpad(rawHold, effDevType);
					out.lx = static_cast<float>(ks.ex_status.fs.stick.x);
					out.ly = static_cast<float>(ks.ex_status.fs.stick.y);
					out.rx = 0.0f;
					out.ry = 0.0f;
					out.hasRawKpad = true;
					out.kpadDevType = kWAPDevFreestyle;
					out.kpadHold = static_cast<uint16_t>(rawHold & 0x7F1Fu);
					out.kpadFsStickX = std::isfinite(static_cast<float>(ks.ex_status.fs.stick.x))
						? std::clamp(static_cast<float>(ks.ex_status.fs.stick.x), -1.0f, 1.0f) : 0.0f;
					out.kpadFsStickY = std::isfinite(static_cast<float>(ks.ex_status.fs.stick.y))
						? std::clamp(static_cast<float>(ks.ex_status.fs.stick.y), -1.0f, 1.0f) : 0.0f;
					out.kpadAccSpeed = std::isfinite(static_cast<float>(ks.acc_speed))
						? std::max(0.0f, static_cast<float>(ks.acc_speed)) : 0.0f;
					out.kpadAccX = std::isfinite(static_cast<float>(ks.acc.x)) ? static_cast<float>(ks.acc.x) : 0.0f;
					out.kpadAccY = std::isfinite(static_cast<float>(ks.acc.y)) ? static_cast<float>(ks.acc.y) : 0.0f;
					out.kpadAccVertX = std::isfinite(static_cast<float>(ks.accVertical.x))
						? std::clamp(static_cast<float>(ks.accVertical.x), -1.0f, 1.0f) : 0.0f;
				}
				else if (effDevType == kWAPDevCore)
				{
					const uint32_t rawHold = static_cast<uint32_t>(ks.hold);
					out.buttons = ConvertWiimoteButtonsToVpad(rawHold, effDevType);
					const bool dLeft = (rawHold & kWPADButton_Up) != 0u;
					const bool dRight = (rawHold & kWPADButton_Down) != 0u;
					const bool dDown = (rawHold & kWPADButton_Left) != 0u;
					const bool dUp = (rawHold & kWPADButton_Right) != 0u;
					out.lx = (dLeft && !dRight) ? -1.0f : ((dRight && !dLeft) ? 1.0f : 0.0f);
					out.ly = (dUp && !dDown) ? 1.0f : ((dDown && !dUp) ? -1.0f : 0.0f);
					out.rx = 0.0f;
					out.ry = 0.0f;
					out.hasRawKpad = true;
					out.kpadDevType = kWAPDevCore;
					out.kpadHold = static_cast<uint16_t>(rawHold & 0x1F1Fu);
				}
				else
				{
					out.buttons = ConvertProButtonsToVpad(ks.ex_status.uc.hold);
					out.lx = static_cast<float>(ks.ex_status.uc.lstick.x);
					out.ly = static_cast<float>(ks.ex_status.uc.lstick.y);
					out.rx = static_cast<float>(ks.ex_status.uc.rstick.x);
					out.ry = static_cast<float>(ks.ex_status.uc.rstick.y);
				}
				return true;
			};
			auto sampleWpad = [&](bool requireConnected) -> bool {
				const uint32_t activeCh = g_activeLocalKpadChannel.load(std::memory_order_acquire);
				if (activeCh < InputManager::kMaxWPADControllers && sampleWpadChannel(activeCh, requireConnected))
					return true;
				for (size_t ch = 0u; ch < InputManager::kMaxWPADControllers; ++ch)
				{
					if (ch == activeCh)
						continue;
					if (sampleWpadChannel(ch, requireConnected))
						return true;
				}
				return false;
			};
			if (activeSrc == OnlinePlugin::LocalPadSource::Kpad)
				return sampleWpad(true) || sampleVpad(true) || sampleWpad(false) || sampleVpad(false);
			return sampleVpad(true) || sampleWpad(true) || sampleVpad(false) || sampleWpad(false);
		}

		// Background 1000 Hz mapped-controller sampler callback (W1.4).
		// Returns false (zero polling overhead) when WUP-028 physical USB is active or scripts/harness drive input.
		bool SampleLiveMappedPadForOnlineSampler(PadInput& out)
		{
			out = PadInput{};
			if (!g_net.IsConnected() || g_net.HasLocalScript() || RollbackHarness::IsVirtualControllerActive())
				return false;

			const auto activeSrc = OnlinePlugin::GetActiveLocalPadSource();
			if (g_net.IsSlotGC(g_net.LocalPlayer()))
			{
				if (activeSrc == OnlinePlugin::LocalPadSource::GameCube)
				{
					uint32_t physPort = 0u;
					if (nsyshid::GameCubeAdapterDevice::TryDetectFirstConnectedPhysicalPort(physPort))
						return false;
					const uint32_t localGcPort = g_net.GcLocalPort();
					const uint32_t fallbackPort = (localGcPort < static_cast<uint32_t>(nsyshid::GameCubeAdapterDevice::kTotalGcPorts)) ? localGcPort : 0u;
					GameCube::PadStatus gc{};
					uint32_t rawVpad = 0u;
					if (!nsyshid::GameCubeAdapterDevice::SampleMappedHostPadForOnline(fallbackPort, gc, &rawVpad))
						return false;
					out.hasRawGC = true;
					out.rawGC = gc;
					out.rawMappedVpadButtons = rawVpad;
					return true;
				}
				GameCube::PadStatus gc{};
				uint32_t rawVpad = 0u;
				if (!nsyshid::GameCubeAdapterDevice::SampleMappedHostPadForOnline(0u, gc, &rawVpad))
					return false;
				out.hasRawGC = true;
				out.rawGC = gc;
				out.rawMappedVpadButtons = rawVpad;
				return true;
			}

			return SampleLiveNonGcMappedPad(activeSrc, out);
		}

		void EnsureMappedSamplerWired()
		{
			g_net.SetMappedSamplerFn(&SampleLiveMappedPadForOnlineSampler);
		}

		PadInput SampleLocalNetInput(uint64_t frameIdx, double subframePhase, bool useScheduledDue = false, bool* outHarnessOverride = nullptr)
		{
			if (outHarnessOverride)
				*outHarnessOverride = false;
			PadInput out{};
			if (RollbackHarness::TryGetInjectedPad(g_net.LocalPlayer(), frameIdx, out))
			{
				if (outHarnessOverride)
					*outHarnessOverride = true;
				return out;
			}
			if (g_net.LocalPlayer() != 0 && RollbackHarness::TryGetInjectedPad(0, frameIdx, out))
			{
				if (outHarnessOverride)
					*outHarnessOverride = true;
				return out;
			}
			if (g_net.TryReadLocalScriptInput(frameIdx, subframePhase, out))
				return out;
			const int64_t dueNs = useScheduledDue ? GetCurrentFrameDueNs() : 0LL;
			const GameCube::Clock::time_point dueTp = (dueNs > 0LL)
				? GameCube::Clock::time_point(std::chrono::nanoseconds(dueNs))
				: GameCube::Clock::time_point{};
			const auto activeSrc = OnlinePlugin::GetActiveLocalPadSource();
			if (g_net.IsSlotGC(g_net.LocalPlayer()))
			{
				GameCube::PadStatus gc{};
				if (RollbackHarness::TryGetInjectedGCPad(g_net.LocalPlayer(), frameIdx, gc) ||
				    (g_net.LocalPlayer() != 0 && RollbackHarness::TryGetInjectedGCPad(0, frameIdx, gc)))
				{
					if (outHarnessOverride)
						*outHarnessOverride = true;
					out.hasRawGC = true;
					out.rawGC = gc;
					return out;
				}
				uint32_t sampledRawMappedVpad = 0u;
				auto samplePort = [&](uint32_t port, bool allowMappedFallback) -> bool {
					sampledRawMappedVpad = 0u;
					return useScheduledDue
						? nsyshid::GameCubeAdapterDevice::SampleLocalHostPadAt(port, dueTp, gc, allowMappedFallback, &sampledRawMappedVpad)
						: nsyshid::GameCubeAdapterDevice::SampleLocalHostPad(port, gc, allowMappedFallback, &sampledRawMappedVpad);
				};
				if (activeSrc == OnlinePlugin::LocalPadSource::GameCube)
				{
					const uint32_t localGcPort = g_net.GcLocalPort();
					const auto portOrder = GcAdapterPortOrder(localGcPort);
					std::array<bool, 8> sampledPorts{};
					std::array<GameCube::PadStatus, 8> sampledPads{};
					std::array<uint32_t, 8> sampledRawVpad{};

					const uint32_t primaryPort = portOrder[0];
					if (samplePort(primaryPort, /*allowMappedFallback=*/false))
					{
						out.hasRawGC = true;
						out.rawGC = gc;
						out.rawMappedVpadButtons = sampledRawMappedVpad;
						return out;
					}
					for (size_t i = 1u; i < portOrder.size(); ++i)
					{
						const uint32_t p = portOrder[i];
						GameCube::PadStatus spareGc{};
						uint32_t spareVpad = 0u;
						const bool ok = useScheduledDue
							? nsyshid::GameCubeAdapterDevice::SampleLocalHostPadAt(p, dueTp, spareGc, /*allowMappedFallback=*/false, &spareVpad)
							: nsyshid::GameCubeAdapterDevice::SampleLocalHostPad(p, spareGc, /*allowMappedFallback=*/false, &spareVpad);
						sampledPorts[p] = ok;
						sampledPads[p] = spareGc;
						sampledRawVpad[p] = spareVpad;
					}
					uint32_t selectedPort = primaryPort;
					bool committedSwitch = false;
					if (SelectMidMatchGcPort(localGcPort, sampledPorts, sampledPads, selectedPort, committedSwitch))
					{
						if (committedSwitch)
						{
							g_net.SetGcLocalPort(selectedPort);
							OnlinePlugin::SetActiveLocalGcPort(selectedPort);
						}
						out.hasRawGC = true;
						out.rawGC = sampledPads[selectedPort];
						out.rawMappedVpadButtons = sampledRawVpad[selectedPort];
						return out;
					}
					const uint32_t fallbackPort = (localGcPort < static_cast<uint32_t>(nsyshid::GameCubeAdapterDevice::kTotalGcPorts)) ? localGcPort : 0u;
					if (samplePort(fallbackPort, /*allowMappedFallback=*/true))
					{
						out.hasRawGC = true;
						out.rawGC = gc;
						out.rawMappedVpadButtons = sampledRawMappedVpad;
						return out;
					}
				}
				else
				{
					if (samplePort(0u, /*allowMappedFallback=*/true))
					{
						out.hasRawGC = true;
						out.rawGC = gc;
						out.rawMappedVpadButtons = sampledRawMappedVpad;
						return out;
					}
				}
				out.hasRawGC = true;
				out.rawGC = GameCube::PadStatus::Neutral();
				return out;
			}
			if (useScheduledDue)
			{
				const auto now = GameCube::Clock::now();
				GameCube::Clock::time_point dataAt = now;
				bool gotSample = false;
				if (PadMonotonicTracker<PadInput, 1>::ShouldQueryHistoricalAt(dueTp, now))
				{
					PadInput histPad{};
					if (g_net.TryGetMappedPadAt(dueTp, histPad) && !histPad.hasRawGC)
					{
						out = histPad;
						dataAt = dueTp;
						gotSample = true;
					}
				}
				if (!gotSample)
					gotSample = SampleLiveNonGcMappedPad(activeSrc, out);
				if (gotSample)
				{
					std::scoped_lock lk(g_nonGcPadMonotonicMtx);
					(void)g_nonGcPadMonotonic.ApplyMonotonicClamp(0u, out, dataAt, /*monotonicEnabled=*/true);
				}
				return out;
			}
			(void)SampleLiveNonGcMappedPad(activeSrc, out);
			return out;
		}

		void FillSnapshotTiming(FrameSnapshot& snap, int32_t coreIndex) noexcept
		{
			snap.simFrame = g_simFrame;
			snap.coreIndex = coreIndex;
			snap.virtualCycles = g_virtualCycles.load(std::memory_order_relaxed);
			snap.nextVsyncCycle = g_nextVsyncCycle;
			snap.nextAxCycle = g_nextAxCycle;
			snap.decStart = ppcMainThreadDECCycleStart;
			snap.decValue = ppcMainThreadDECCycleValue;
			snap.cyclesSince2000Timer = ppcCyclesSince2000TimerClock;
		}

		// Captures /dev/fsa rollback state strictly OUTSIDE any IPC_ScopedRamSnapshotBarrier
		// (prevents AB-BA deadlock with IOSU-FSA holding s_fsaRollbackMutex across IOS_ResourceReply).
		void CaptureFsaHleBlob(FrameSnapshot& snap)
		{
			snap.fsaSnap = iosu::fsa::Rollback_CaptureState();
		}

		void CaptureNonFsaHleBlobs(FrameSnapshot& snap)
		{
			snap.threadEpoch = coreinit::Rollback_CaptureThreads(snap.threadsSnap);
			snap.alarmEpoch = coreinit::Rollback_CaptureAlarms(snap.alarmsBlob);
			GX2::Rollback_CaptureState(snap.gx2Blob);
			TCL::Rollback_CaptureState(snap.tclBlob);
			snd_core::Rollback_CaptureState(snap.audioBlob);
			vpad::Rollback_CaptureState(snap.vpadBlob);
			padscore::Rollback_CaptureState(snap.padscoreBlob);
			nsyshid::Rollback_CaptureState(snap.hidBlob);
			nn::hpad::Rollback_CaptureState(snap.hpadBlob);
			LatteTiming_CaptureRollbackState(snap.latteTimingBlob);
			snap.h264Snap = H264::Rollback_CaptureState();
		}

		void RestoreHleBlobsHostState(const FrameSnapshot& snap,
		                              bool preserveAudio = false,
		                              std::span<const uint32_t> excludedAudioThreads = {},
		                              std::span<const std::pair<uint32_t, uint32_t>> excludedAudioRam = {})
		{
			coreinit::Rollback_RestoreThreadsHostState(snap.threadsSnap, excludedAudioThreads);
			coreinit::Rollback_RestoreAlarms(snap.alarmsBlob, excludedAudioRam);
			GX2::Rollback_RestoreState(snap.gx2Blob);
			TCL::Rollback_RestoreState(snap.tclBlob);
			if (!preserveAudio)
				snd_core::Rollback_RestoreState(snap.audioBlob);
			vpad::Rollback_RestoreState(snap.vpadBlob);
			padscore::Rollback_RestoreState(snap.padscoreBlob);
			nsyshid::Rollback_RestoreState(snap.hidBlob);
			nn::hpad::Rollback_RestoreState(snap.hpadBlob);
			LatteTiming_RestoreRollbackState(snap.latteTimingBlob);
			H264::Rollback_RestoreState(snap.h264Snap);
			if (!preserveAudio)
				iosu::fsa::Rollback_RestoreState(snap.fsaSnap);
		}

		void RestoreHleBlobs(const FrameSnapshot& snap)
		{
			RestoreHleBlobsHostState(snap);
			coreinit::Rollback_RebuildCoreRunQueueCounts();
		}

		bool OverlapHleEnabled()
		{
			static const bool enabled = [] {
				const char* v = std::getenv("CEMU_COW_OVERLAP_HLE");
				return !(v && v[0] == '0');
			}();
			return enabled;
		}

		void CaptureSnapshot(FrameSnapshot& snap, int32_t coreIndex, bool captureMemoryDelta)
		{
			const uint64_t t0 = NowNs();
			FillSnapshotTiming(snap, coreIndex);

			const bool logProf = (g_test.phase == TestPhase::RunA || g_test.phase == TestPhase::RunBVerify) && g_simFrame <= 3;
			CowSnapshotProfile cowProf{};
			double hleMs = 0.0;

			// Enforce global lock order: capture /dev/fsa state BEFORE arming IPC_ScopedRamSnapshotBarrier
			// so an in-flight FSAIoThread holding s_fsaRollbackMutex across IOS_ResourceReply can never
			// AB-BA deadlock against Rollback_CaptureState (#601).
			ExecuteDeadlockFreeSnapshotCapture(
				[&]() {
					const uint64_t tf0 = NowNs();
					CaptureFsaHleBlob(snap);
					hleMs += static_cast<double>(NowNs() - tf0) / 1e6;
				},
				[&]() {
					coreinit::IPC_ScopedRamSnapshotBarrier ipcRamBarrier(std::chrono::milliseconds(50));
					if (captureMemoryDelta)
					{
						const bool isResim = g_resimulating.load(std::memory_order_relaxed);
						// Compute incremental full-RAM XOR hash only when a consumer needs it (determinism verify /
						// fuzz verify / non-plugin generic netplay). StressLoop and gameplay-checksum plugins skip it.
						const bool needRamHash =
							g_test.phase == TestPhase::RunA ||
							g_test.phase == TestPhase::RunBVerify ||
							g_test.phase == TestPhase::RunCDiverge ||
							(g_test.phase == TestPhase::FuzzLoop && g_fuzz.verify) ||
							(g_net.IsConnected() && !OnlinePlugin::IsGameplayRollbackEnabled());
						if (OverlapHleEnabled())
						{
							snap.cowSnapId = g_cow.Snapshot(&cowProf, [&]() {
								const uint64_t th0 = NowNs();
								CaptureNonFsaHleBlobs(snap);
								hleMs += static_cast<double>(NowNs() - th0) / 1e6;
							}, isResim, needRamHash);
						}
						else
						{
							snap.cowSnapId = g_cow.Snapshot(&cowProf, {}, isResim, needRamHash);
							const uint64_t th0 = NowNs();
							CaptureNonFsaHleBlobs(snap);
							hleMs += static_cast<double>(NowNs() - th0) / 1e6;
						}
						if (logProf)
						{
							cemuLog_log(LogType::Force,
								"[RollbackProf] hot={} unsh={} faults={} dirtyPg={} gran={} ({:.1f} KiB) cow={:.3f}ms (fin={:.3f} unshH={:.3f} set={:.3f} prom={:.3f}) hle={:.3f}ms",
								cowProf.hotPages, cowProf.openUnshadowed, cowProf.faultsSincePrev,
								cowProf.dirtyPages, cowProf.dirtyGranules, static_cast<double>(cowProf.bytesLogged) / 1024.0,
								cowProf.totalMs, cowProf.finalizeMs, cowProf.unshadowedHashMs, cowProf.settleMs, cowProf.promoteMs, hleMs);
						}
					}
					else
					{
						snap.cowSnapId = g_cow.CurrentSnapId();
						const uint64_t th0 = NowNs();
						CaptureNonFsaHleBlobs(snap);
						hleMs += static_cast<double>(NowNs() - th0) / 1e6;
					}
				});

			const bool recordLiveNet = g_net.IsConnected() && g_test.saveMs.size() < 4096;
			if (captureMemoryDelta && (g_test.phase == TestPhase::StressLoop || g_test.phase == TestPhase::FuzzLoop || recordLiveNet) && !g_resimulating.load(std::memory_order_relaxed))
			{
				g_test.saveMs.push_back(static_cast<double>(NowNs() - t0) / 1e6);
				g_test.saveCowMs.push_back(cowProf.totalMs);
				g_test.saveHleMs.push_back(hleMs);
				g_test.dirtyPages.push_back(cowProf.dirtyPages);
				g_test.bytesLogged.push_back(cowProf.bytesLogged);
				g_test.faults.push_back(cowProf.faultsSincePrev);
			}
		}

		bool RestoreToFrame(uint64_t targetSimFrame, int32_t& coreIndexOut, bool liveCleanHint = true, bool abortPendingDraws = true)
		{
			if (g_history.empty())
				return false;
			size_t targetIdx = g_history.size();
			for (size_t i = 0; i < g_history.size(); ++i)
			{
				if (g_history[i].simFrame == targetSimFrame)
				{
					targetIdx = i;
					break;
				}
			}
			if (targetIdx >= g_history.size())
				return false;

			// Ensure async GPU execution is fully idle before rewinding guest RAM.
			// During live paced online netplay (abortPendingDraws == false), let LatteThread
			// finish drawing & swapping the already-committed live frame N-1 instead of aborting
			// IT_HLE_TRIGGER_SCANBUFFER_SWAP mid-flight (which drops 1-in-3 frames during prepaid
			// rollbacks). Unpaced offline fuzz/test/seek paths may still abort abandoned draws.
			// If a GPU->guest-RAM write occurred before or during the drain (e.g. occlusion query / readback),
			// it may have mutated an already-hot page after the latest snapshot without triggering a CoW fault,
			// so force a full hot-page restore instead of the liveClean fast path.
			const bool gpuWroteBeforeDrain = TCL::Rollback_ConsumeFrameHasGpuGuestWrite();
			const uint64_t tgpu0 = NowNs();
			TCL::Rollback_WaitGpuIdle(abortPendingDraws);
			const double preRestoreGpuMs = static_cast<double>(NowNs() - tgpu0) / 1e6;
			const bool gpuWroteDuringDrain = TCL::Rollback_ConsumeFrameHasGpuGuestWrite();
			g_prevRenderedHostMarker = 0;
			ResetLiveFrameGpuSwapTracking();

			// Quiesce any in-flight host IOSU async IPC and advance snapshot epoch so late
			// pre-restore replies cannot write into rewound guest RAM or trip IPCDriver asserts.
			// When rollback-free audio is active and only verified excluded-audio /dev/fsa reads
			// remain in flight, extend the clean drain wait up to 250ms so disk/OneDrive spikes
			// finish completely (inFlight == 0) BEFORE g_cow.Restore() begins.
			const bool preserveAudio = OnlinePlugin::IsRollbackFreeAudioActive();
			const auto ipcQuiesce = coreinit::IPC_QuiesceForSnapshot(
				std::chrono::milliseconds(50),
				/*advanceEpoch=*/true,
				/*preserveExcludedAudio=*/preserveAudio,
				std::chrono::milliseconds(250));
			if (!ipcQuiesce.quiesced)
			{
				cemuLog_log(LogType::Force, "[Rollback] Warning: RestoreToFrame IPC quiesce timed out after {:.2f} ms (inFlight={}, audioFs={}, deliveries={}, epoch={})",
					ipcQuiesce.waitedMs, ipcQuiesce.remainingInFlight, ipcQuiesce.remainingExcludedAudio, ipcQuiesce.remainingDeliveries, ipcQuiesce.newEpoch);
			}

			const uint64_t t0 = NowNs();
			const FrameSnapshot& snap = g_history[targetIdx];
			CowRestoreProfile cowProf{};
			double hleMs = 0.0;

			// Rollback-free audio preservation: reconcile speculative NUSound2 refcounts and snapshot
			// live sub-page audio bytes + excluded audio OSThread_t structs BEFORE g_cow.Restore().
			ActiveAudioExclusionLayout audioLayout{};
			struct SavedByteSpan
			{
				uint32_t va = 0u;
				std::vector<uint8_t> bytes;
			};
			struct SavedAudioThread
			{
				uint32_t va = 0u;
				uint8_t liveCoreMask = 0u;
				std::array<uint8_t, sizeof(OSThread_t)> bytes{};
			};
			std::vector<SavedByteSpan> savedSubPages;
			std::vector<SavedAudioThread> savedAudioThreads;
			std::vector<coreinit::SavedExcludedAudioIpcCallback> savedAudioIpcCallbacks;
			// Always notify the active online plugin BEFORE g_cow.Restore() regardless of
			// preserveAudio, so speculative-KO match-end gates rewind cleanly even when
			// rollback-free audio is off (CEMU_ROLLBACK_FREE_AUDIO=0 / full-RAM verify).
			OnlinePlugin::OnBeforeRollbackRestore(static_cast<int32_t>(targetSimFrame));
			if (preserveAudio)
			{
				audioLayout = CollectActiveAudioExclusionLayout();
				coreinit::IPC_CollectPendingExcludedAudioCallbacks(audioLayout.ram.allExcludedRam, savedAudioIpcCallbacks);
				savedSubPages.reserve(audioLayout.ram.subPagePreserved.size());
				for (const auto& [s0, s1] : audioLayout.ram.subPagePreserved)
				{
					if (s1 <= s0 || !memory_isAddressRangeAccessible(s0, s1 - s0))
						continue;
					SavedByteSpan sb{};
					sb.va = s0;
					sb.bytes.resize(s1 - s0);
					std::memcpy(sb.bytes.data(), memory_base + s0, sb.bytes.size());
					savedSubPages.push_back(std::move(sb));
				}
				savedAudioThreads.reserve(audioLayout.excludedThreads.size());
				for (uint32_t tVa : audioLayout.excludedThreads)
				{
					if (tVa == 0u || !memory_isAddressRangeAccessible(tVa, sizeof(OSThread_t)))
						continue;
					const OSThread_t* t = MEMPTR<OSThread_t>(tVa).GetPtr();
					if (!t)
						continue;
					SavedAudioThread st{};
					st.va = tVa;
					for (sint32 c = 0; c < Espresso::CORE_COUNT; ++c)
					{
						if (!t->currentRunQueue[c].IsNull())
							st.liveCoreMask |= static_cast<uint8_t>(1u << c);
					}
					std::memcpy(st.bytes.data(), t, sizeof(OSThread_t));
					savedAudioThreads.push_back(st);
				}
			}

			// Overlap pure-host HLE restore (fibers, Poyo state, alarms, GX2, TCL, audio, input, H264, FSA)
			// on part 0 concurrently with helper threads rewinding guest RAM! Then restore preserved audio
			// sub-pages/OSThread_t structs and rebuild g_coreRunQueueThreadCount[0..2] once guest RAM is restored.
			const bool effectiveLiveClean = liveCleanHint && !gpuWroteBeforeDrain && !gpuWroteDuringDrain;
			auto restoreHostAlongside = [&]() {
				const uint64_t th0 = NowNs();
				g_simFrame = snap.simFrame;
				coreIndexOut = snap.coreIndex;
				g_virtualCycles.store(snap.virtualCycles, std::memory_order_relaxed);
				g_nextVsyncCycle = snap.nextVsyncCycle;
				g_nextAxCycle = snap.nextAxCycle;
				g_lastAllowedAxCycle = snap.virtualCycles;
				ppcMainThreadDECCycleStart = snap.decStart;
				ppcMainThreadDECCycleValue = snap.decValue;
				ppcCyclesSince2000TimerClock = snap.cyclesSince2000Timer;
				RestoreHleBlobsHostState(snap, preserveAudio, audioLayout.excludedThreads, audioLayout.ram.allExcludedRam);
				hleMs = static_cast<double>(NowNs() - th0) / 1e6;
			};
			if (OverlapHleEnabled())
			{
				if (!g_cow.Restore(snap.cowSnapId, effectiveLiveClean, &cowProf, restoreHostAlongside))
					return false;
			}
			else
			{
				if (!g_cow.Restore(snap.cowSnapId, effectiveLiveClean, &cowProf))
					return false;
				restoreHostAlongside();
			}

			if (preserveAudio)
			{
				// 1) Capture each excluded thread's restored activeThreadChain (keeps g_activeThreadQueue valid)
				//    and cleanly unlink excluded threads from the snapshot's restored core run queues.
				std::vector<coreinit::OSThreadLink> restoredActiveChains;
				std::vector<uint32_t> savedThreadVas;
				std::vector<uint8_t> savedCoreMasks;
				restoredActiveChains.reserve(savedAudioThreads.size());
				savedThreadVas.reserve(savedAudioThreads.size());
				savedCoreMasks.reserve(savedAudioThreads.size());
				for (const auto& st : savedAudioThreads)
				{
					const OSThread_t* tRestored = MEMPTR<OSThread_t>(st.va).GetPtr();
					restoredActiveChains.push_back(tRestored->activeThreadChain);
					savedThreadVas.push_back(st.va);
					savedCoreMasks.push_back(st.liveCoreMask);
				}
				coreinit::Rollback_UnlinkExcludedThreadsFromRunQueues(savedThreadVas);

				// 2) Restore live sub-page audio bytes (disjoint from excluded OSThread_t structs).
				for (const auto& sb : savedSubPages)
				{
					g_cow.EnsureWritableRange(memory_base + sb.va, sb.bytes.size());
					std::memcpy(memory_base + sb.va, sb.bytes.data(), sb.bytes.size());
				}

				// 3) Restore live excluded OSThread_t structs, keep restored activeThreadChain, and relink run queues.
				for (size_t i = 0; i < savedAudioThreads.size(); ++i)
				{
					const auto& st = savedAudioThreads[i];
					OSThread_t* tDst = MEMPTR<OSThread_t>(st.va).GetPtr();
					g_cow.EnsureWritableRange(tDst, sizeof(OSThread_t));
					std::memcpy(tDst, st.bytes.data(), sizeof(OSThread_t));
					tDst->activeThreadChain = restoredActiveChains[i];
				}
				coreinit::Rollback_RelinkExcludedThreadsToRunQueues(savedThreadVas, savedCoreMasks);
				coreinit::IPC_ReconcileExcludedAudioCallbacks(audioLayout.ram.allExcludedRam, savedAudioIpcCallbacks);
			}
			coreinit::Rollback_RebuildCoreRunQueueCounts();

			// Defer snapshot slot teardown off the restore critical path (drained on next TrimHistory).
			while (g_history.size() > targetIdx + 1)
			{
				g_deferredRecycle.push_back(std::move(g_history.back()));
				g_history.pop_back();
			}

			const double ms = static_cast<double>(NowNs() - t0) / 1e6;
			const bool recordLiveRestore = g_net.IsConnected() && g_test.restoreMs.size() < 4096;
			if (g_test.phase == TestPhase::StressLoop || g_test.phase == TestPhase::FuzzLoop || recordLiveRestore)
			{
				g_test.restoreMs.push_back(ms);
				g_test.restoreCowMs.push_back(cowProf.totalMs);
				g_test.restoreHleMs.push_back(hleMs);
				g_test.preRestoreGpuWaitMs.push_back(preRestoreGpuMs);
			}
			return true;
		}

		double Pct(std::vector<double> v, double q)
		{
			if (v.empty()) return 0.0;
			std::sort(v.begin(), v.end());
			return v[static_cast<size_t>(std::min<double>(v.size() - 1, q * (v.size() - 1) + 0.5))];
		}
		double Mean(const std::vector<double>& v)
		{
			if (v.empty()) return 0.0;
			double s = 0;
			for (double x : v) s += x;
			return s / v.size();
		}
	}

	bool IsEnabled()
	{
		static const bool enabled = [] {
			const char* a = std::getenv("CEMU_ROLLBACK");
			const char* b = std::getenv("CEMU_ROLLBACK_TEST");
			const char* c = std::getenv("CEMU_NET_PEER");
			const char* d = std::getenv("CEMU_ROLLBACK_FUZZ");
			const char* e = std::getenv("CEMU_SMASH4_GP_ROLLBACK");
			const char* f = std::getenv("CEMU_SMASH4_GP_TEST");
			return LaunchSettings::HasBrawlOnlineRollbackMode() ||
			       LaunchSettings::IsForGloryEnabled() ||
			       LaunchSettings::GetHarnessPort().has_value() ||
			       (a && a[0] && a[0] != '0') || (b && b[0] && b[0] != '0') || (c && c[0]) ||
			       (d && d[0] && d[0] != '0') || (e && e[0] && e[0] != '0') || (f && f[0] && f[0] != '0');
		}();
		return enabled;
	}

	bool IsNetEnabled()
	{
		static const bool netEnabled = [] {
			const char* c = std::getenv("CEMU_NET_PEER");
			return LaunchSettings::HasBrawlOnlineRollbackMode() || (c && c[0] != '\0');
		}();
		return netEnabled;
	}

	bool IsNetConnected()
	{
		return g_net.IsConnected();
	}

	bool IsSessionRunning()
	{
		return g_sessionRunning.load(std::memory_order_relaxed);
	}

	int GetLocalPlayerSlot()
	{
		return g_net.LocalPlayer();
	}

	int GetNetNumPlayers()
	{
		return g_net.NumPlayers();
	}

	uint8_t GetNetActiveSlotMask()
	{
		return ResolveEffectiveRollbackSlotMasks(
			g_net.IsConnected(),
			g_net.ActiveSlotMask(),
			g_net.GcSlotMask(),
			g_replayPlaybackActiveAtomic.load(std::memory_order_acquire),
			g_replayPlaybackPortsMaskAtomic.load(std::memory_order_acquire),
			g_replayPlaybackGcMaskAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackPortsMaskAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackGcMaskAtomic.load(std::memory_order_acquire)).activeSlotMask;
	}

	bool IsGCMode()
	{
		if (g_net.IsConnected())
			return g_net.IsGCMode();
		const auto eff = ResolveEffectiveRollbackSlotMasks(
			false,
			g_net.ActiveSlotMask(),
			g_net.GcSlotMask(),
			g_replayPlaybackActiveAtomic.load(std::memory_order_acquire),
			g_replayPlaybackPortsMaskAtomic.load(std::memory_order_acquire),
			g_replayPlaybackGcMaskAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackPortsMaskAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackGcMaskAtomic.load(std::memory_order_acquire));
		if (eff.isPlayback)
			return eff.gcSlotMask != 0u;
		return g_net.IsGCMode();
	}

	bool IsSlotGC(int slot)
	{
		if (slot < 0 || slot >= 8)
			return false;
		if (g_net.IsConnected())
			return g_net.IsSlotGC(slot);
		const auto eff = ResolveEffectiveRollbackSlotMasks(
			false,
			g_net.ActiveSlotMask(),
			g_net.GcSlotMask(),
			g_replayPlaybackActiveAtomic.load(std::memory_order_acquire),
			g_replayPlaybackPortsMaskAtomic.load(std::memory_order_acquire),
			g_replayPlaybackGcMaskAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackPortsMaskAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackGcMaskAtomic.load(std::memory_order_acquire));
		if (eff.isPlayback)
			return (eff.gcSlotMask & static_cast<uint8_t>(1u << slot)) != 0u;
		return g_net.IsSlotGC(slot);
	}

	uint8_t GetGCModeSlotMask()
	{
		return ResolveEffectiveRollbackSlotMasks(
			g_net.IsConnected(),
			g_net.ActiveSlotMask(),
			g_net.GcSlotMask(),
			g_replayPlaybackActiveAtomic.load(std::memory_order_acquire),
			g_replayPlaybackPortsMaskAtomic.load(std::memory_order_acquire),
			g_replayPlaybackGcMaskAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackPortsMaskAtomic.load(std::memory_order_acquire),
			g_spectatePlaybackGcMaskAtomic.load(std::memory_order_acquire)).gcSlotMask;
	}

	uint32_t GetLocalGCPhysicalPort()
	{
		return g_net.GcLocalPort();
	}

	void SetActiveLocalKpadChannel(uint32_t channel) noexcept
	{
		if (channel < InputManager::kMaxWPADControllers)
			g_activeLocalKpadChannel.store(channel, std::memory_order_release);
	}

	uint32_t GetActiveLocalKpadChannel() noexcept
	{
		return g_activeLocalKpadChannel.load(std::memory_order_acquire);
	}

	int GetEffectiveInputDelay()
	{
		const int live = g_liveDelayOverride.load(std::memory_order_acquire);
		if (live >= 0)
			return std::clamp(live, 0, 9);
		if (const char* envDelay = std::getenv("CEMU_NET_DELAY"); envDelay && envDelay[0])
			return std::clamp(std::atoi(envDelay), 0, 9);
		if (const auto cliDelay = LaunchSettings::GetInputDelay(); cliDelay.has_value())
			return std::clamp(*cliDelay, 0, 9);
		return std::clamp<int>(GetConfig().rollback_input_delay.GetValue(), 0, 9);
	}

	void SetUserInputDelay(int delay)
	{
		const int clamped = std::clamp(delay, 0, 9);
		GetConfig().rollback_input_delay = clamped;
		g_liveDelayOverride.store(clamped, std::memory_order_release);
		g_net.SetInputDelay(clamped);
	}

	bool ShouldDeliverHostRumbleForSlot(int guestRollbackSlot)
	{
		if (IsResimulating())
			return false;
		if (g_replayPlaybackActiveAtomic.load(std::memory_order_acquire) ||
		    g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire))
			return false;
		if (g_net.IsConnected())
			return guestRollbackSlot == g_net.LocalPlayer();
		return true;
	}

	uint64_t GetDeterministicRtcSecondsSince2000()
	{
		InitConfigOnce();
		const uint64_t unixSec = g_net.SessionRtc();
		constexpr uint64_t kEpoch2000Unix = 946684800ULL;
		return (unixSec > kEpoch2000Unix) ? (unixSec - kEpoch2000Unix) : 820454400ULL;
	}

	void InitDeterministicBootClock()
	{
		const char* db = std::getenv("CEMU_ROLLBACK_DETERMINISTIC_BOOT");
		const bool detBoot = (db && db[0] && db[0] != '0');
		if (!IsNetEnabled() && !detBoot && !LaunchSettings::GetHarnessPort().has_value())
			return;
		InitConfigOnce();
		constexpr uint64_t kBootStartCycles = 1'000'000'000ULL;
		g_virtualCycles.store(kBootStartCycles, std::memory_order_relaxed);
		g_nextVsyncCycle = kBootStartCycles + kVsyncPeriodCycles;
		g_nextAxCycle = kBootStartCycles + kAxPeriodCycles;
		g_resimFrameStartCycle = kBootStartCycles;
		g_resimAxFallbackLoggedThisFrame = false;
		g_active.store(true, std::memory_order_seq_cst);
		coreinit::SetSingleThreadSchedulerBypass(!coreinit::__CemuIsMulticoreMode());
		cemuLog_log(LogType::Force, "[RollbackNet] Deterministic boot clock armed from frame 0 (startBootFrame={})",
			g_net.StartBootFrame());
	}

	bool IsActive()
	{
		return g_active.load(std::memory_order_relaxed);
	}

	bool IsResimulating()
	{
		return g_resimulating.load(std::memory_order_relaxed);
	}

	bool IsSkipDspOnResimEnabled()
	{
		static const int s_envOverride = []() -> int {
			const char* v = std::getenv("CEMU_ROLLBACK_SKIP_DSP");
			if (!v || !v[0])
				return -1; // not explicitly set; defer to active game profile
			return (v[0] != '0') ? 1 : 0;
		}();
		if (s_envOverride >= 0)
			return s_envOverride != 0;
		return RollbackGameOpt::ShouldSkipDspOnResim();
	}

	void EnsureWritable(void* ptr, size_t size)
	{
		g_cow.EnsureWritableRange(ptr, size);
	}

	uint64_t GetVirtualCycles()
	{
		return g_virtualCycles.load(std::memory_order_relaxed);
	}

	void AdvanceExecutedCycles(uint64_t coreCycles)
	{
		if (!g_active.load(std::memory_order_relaxed))
			return;
		g_virtualCycles.fetch_add(coreCycles, std::memory_order_relaxed);
	}

	bool IsExcludedAudioThread(uint32_t threadGuestVa) noexcept
	{
		return g_excludedAudioThreadGuard.IsExcluded(threadGuestVa);
	}

	bool ShouldAdvanceVirtualCyclesForThread(uint32_t threadGuestVa, bool parallelCore2, uint32_t assignedCoreIndex) noexcept
	{
		return ShouldAdvanceVirtualCyclesForTimeslice(
			g_active.load(std::memory_order_relaxed),
			parallelCore2,
			assignedCoreIndex,
			threadGuestVa,
			g_excludedAudioThreadGuard);
	}

	bool ShouldUseAudioTimesliceLcg(uint32_t threadGuestVa, bool parallelCore2, uint32_t assignedCoreIndex) noexcept
	{
		return ShouldUseAudioTimesliceLcgForTimeslice(
			g_active.load(std::memory_order_relaxed),
			parallelCore2,
			assignedCoreIndex,
			threadGuestVa,
			g_excludedAudioThreadGuard);
	}

	namespace
	{
		inline bool WantsSkipAxOnResim()
		{
			return g_resimulating.load(std::memory_order_relaxed) &&
			       (OnlinePlugin::IsRollbackFreeAudioActive() || IsSkipDspOnResimEnabled());
		}

		inline bool ShouldSkipAxNow(uint64_t cur)
		{
			if (!WantsSkipAxOnResim())
				return false;
			if (cur > g_resimFrameStartCycle && (cur - g_resimFrameStartCycle) >= kResimSkipAxMaxCycles)
				return false;
			return true;
		}
	}

	void AdvanceIdleToNextEvent(uint64_t soonestAlarmTimerTick)
	{
		if (!g_active.load(std::memory_order_relaxed))
			return;
		const uint64_t cur = g_virtualCycles.load(std::memory_order_relaxed);
		const bool skipAx = ShouldSkipAxNow(cur);
		uint64_t target = skipAx ? g_nextVsyncCycle : std::min(g_nextVsyncCycle, g_nextAxCycle);
		if (skipAx)
		{
			const uint64_t axFallbackCycle = g_resimFrameStartCycle + kResimSkipAxMaxCycles;
			if (axFallbackCycle > cur && axFallbackCycle < target)
				target = axFallbackCycle;
		}
		const uint64_t hidCycle = nsyshid::Rollback_GetSoonestEventCycle();
		if (hidCycle < target)
			target = hidCycle;
		if (soonestAlarmTimerTick != std::numeric_limits<uint64_t>::max() &&
			soonestAlarmTimerTick >= ppcCyclesSince2000TimerClock)
		{
			const uint64_t alarmSystemTicks = soonestAlarmTimerTick - ppcCyclesSince2000TimerClock;
			if (alarmSystemTicks < (std::numeric_limits<uint64_t>::max() / kTimerDiv))
			{
				const uint64_t alarmCycle = alarmSystemTicks * kTimerDiv;
				if (alarmCycle < target)
					target = alarmCycle;
			}
		}
		if (target <= cur)
			target = cur + 2000ULL;
		g_virtualCycles.store(target, std::memory_order_relaxed);
	}

	void TickDeterministicEvents()
	{
		if (!g_active.load(std::memory_order_relaxed))
			return;
		const uint64_t cur = g_virtualCycles.load(std::memory_order_relaxed);
		const bool wantSkipAx = WantsSkipAxOnResim();
		const bool skipAx = ShouldSkipAxNow(cur);
		if (skipAx)
		{
			// Keep AX schedule aligned with virtual time without queueing AX/DSP work during silent resim.
			while (cur >= g_nextAxCycle)
				g_nextAxCycle += kAxPeriodCycles;
		}
		else if (cur >= g_nextAxCycle)
		{
			if (wantSkipAx)
			{
				// Stall-breaker tripped: avoid firing a multi-tick catch-up burst on the first fallback tick.
				while (g_nextAxCycle + kAxPeriodCycles <= cur)
					g_nextAxCycle += kAxPeriodCycles;
				if (!g_resimAxFallbackLoggedThisFrame)
				{
					g_resimAxFallbackLoggedThisFrame = true;
					g_resimAxFallbackCount++;
					if (g_resimAxFallbackCount <= 8 || (g_resimAxFallbackCount & (g_resimAxFallbackCount - 1)) == 0)
					{
						cemuLog_log(LogType::Force,
							"[Rollback] SKIP_DSP stall breaker triggered on simFrame={} (elapsed={:.1f}ms, count={}); yielding AX tick to unblock audio wait",
							g_simFrame,
							static_cast<double>(cur - g_resimFrameStartCycle) * 1000.0 / static_cast<double>(kCoreClock),
							g_resimAxFallbackCount);
					}
				}
			}
			g_nextAxCycle += kAxPeriodCycles;
			if (!wantSkipAx && g_audioClockPacer.IsInitialized())
			{
				const bool needRefill = HostAudioNeedsAdditionalBlocks();
				g_audioClockPacer.TopUp(NowNs(), needRefill);
				const bool fenceFallback = (cur > g_lastAllowedAxCycle) &&
					((cur - g_lastAllowedAxCycle) >= kResimSkipAxMaxCycles);
				if (g_audioClockPacer.TryConsumeTick(needRefill, fenceFallback))
				{
					g_lastAllowedAxCycle = cur;
					snd_core::AXOut_updateDeterministic();
				}
			}
			else
			{
				g_lastAllowedAxCycle = cur;
				snd_core::AXOut_updateDeterministic();
			}
		}
		if (cur >= g_nextVsyncCycle)
		{
			g_nextVsyncCycle += kVsyncPeriodCycles;
			LatteTiming_signalVsync();
		}
		nsyshid::Rollback_TickDeterministic(cur);
		coreinit::alarm_update();
	}

	void MarkFrameBoundary()
	{
		g_pendingBoundary.store(true, std::memory_order_release);
	}

	bool HasPendingBoundary()
	{
		return g_pendingBoundary.load(std::memory_order_acquire);
	}

	uint64_t GetSimFrame()
	{
		return g_simFrameAtomic.load(std::memory_order_acquire);
	}

	uint64_t GetBootSwapCount()
	{
		return g_bootSwapCountAtomic.load(std::memory_order_acquire);
	}

	bool WaitForBootFrame(uint64_t targetFrame, uint64_t timeoutMs)
	{
		std::unique_lock lk(g_boundaryCvMtx);
		const bool reached = g_boundaryCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] {
			return g_boundaryShuttingDown.load(std::memory_order_acquire) ||
			       g_bootSwapCountAtomic.load(std::memory_order_acquire) >= targetFrame;
		});
		return reached && !g_boundaryShuttingDown.load(std::memory_order_acquire);
	}

	void SetHarnessPaused(bool paused)
	{
		std::lock_guard lk(g_boundaryCvMtx);
		g_harnessPaused = paused;
		if (!paused)
			g_harnessStepFrames = 0;
		g_boundaryCv.notify_all();
	}

	bool IsHarnessPaused()
	{
		std::lock_guard lk(g_boundaryCvMtx);
		return g_harnessPaused;
	}

	void RequestHarnessFrameAdvance(uint64_t frames)
	{
		std::lock_guard lk(g_boundaryCvMtx);
		g_harnessStepFrames += frames;
		g_boundaryCv.notify_all();
	}

	void CancelBoundaryWaits() noexcept
	{
		g_boundaryShuttingDown.store(true, std::memory_order_release);
		{
			std::lock_guard lk(g_boundaryCvMtx);
			g_harnessPaused = false;
			g_harnessStepFrames = 0;
		}
		{
			std::lock_guard lk(g_replayPlayMtx);
		}
		g_boundaryCv.notify_all();
		g_replayCtrlCv.notify_all();
		g_spectatePacingTimer.Cancel();
	}

	void NotifyBrawlOnlineRoomMembers(int localSlot, const std::vector<BrawlOnline::RoomMember>& members,
	                                  const std::string& mmHost, uint16_t mmPort, const std::string& token, bool probed)
	{
		g_net.UpdateRoomMembers(localSlot, members, mmHost, mmPort, token, probed);
	}

	void NotifyBrawlOnlineInputDelay(int delay)
	{
		const int clamped = std::clamp(delay, 0, 9);
		g_liveDelayOverride.store(clamped, std::memory_order_release);
		g_net.SetInputDelay(clamped);
	}

	void NotifyBrawlOnlineController(const std::string& controller)
	{
		g_net.SetControllerMode(controller);
	}

	void NotifyBrawlOnlineRoomLeft()
	{
		g_net.StopSession();
	}

	std::string GetBrawlOnlineProbeState()
	{
		return g_net.ProbeState();
	}

	std::optional<std::string> HarnessNetplayHost(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                              int delay, bool gcMode, uint64_t startBootFrame)
	{
		InitConfigOnce();
		return g_net.ConfigureDirectHost(localPort, peerHost, peerPort, delay, gcMode, startBootFrame);
	}

	std::optional<std::string> HarnessNetplayJoin(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                              int slot, int delay, bool gcMode, uint64_t startBootFrame)
	{
		InitConfigOnce();
		return g_net.ConfigureDirectJoin(localPort, peerHost, peerPort, slot, delay, gcMode, startBootFrame);
	}

	std::optional<std::string> HarnessNetplayStart()
	{
		return g_net.RequestDirectStart();
	}

	void HarnessNetplayLeave()
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		g_net.StopSession();
		g_sessionRunning.store(false, std::memory_order_release);
		g_hasActiveNetOp = false;
		if (coreinit::__CemuIsParallelCore2())
			coreinit::Rollback_RebuildCoreRunQueueCounts();
	}

	void FillHarnessNetplayStatus(picojson::object& out)
	{
		out = g_net.BuildNetplayStatusJson();
	}

	void FillHarnessRollbackTimings(picojson::object& out)
	{
		out["save_ms_p50"] = picojson::value(Pct(g_test.saveMs, 0.50));
		out["save_ms_p95"] = picojson::value(Pct(g_test.saveMs, 0.95));
		out["save_ms_mean"] = picojson::value(Mean(g_test.saveMs));
		out["save_samples"] = picojson::value(static_cast<double>(g_test.saveMs.size()));
		out["restore_ms_p50"] = picojson::value(Pct(g_test.restoreMs, 0.50));
		out["restore_ms_p95"] = picojson::value(Pct(g_test.restoreMs, 0.95));
		out["restore_ms_mean"] = picojson::value(Mean(g_test.restoreMs));
		out["restore_samples"] = picojson::value(static_cast<double>(g_test.restoreMs.size()));
		out["resim4_ms_p50"] = picojson::value(Pct(g_test.resim4Ms, 0.50));
		out["resim4_ms_p95"] = picojson::value(Pct(g_test.resim4Ms, 0.95));
		out["resim4_ms_mean"] = picojson::value(Mean(g_test.resim4Ms));
		out["stress_rollbacks_done"] = picojson::value(static_cast<double>(g_test.stressRollbacksDone));
		out["test_done"] = picojson::value(g_test.phase == TestPhase::Done);
		out["hot_pages"] = picojson::value(static_cast<double>(g_cow.HotPageCount()));
		out["opt_level"] = picojson::value(static_cast<double>(RollbackGameOpt::GetActiveOptLevel()));
	}

	bool IsTestWaitingStart()
	{
		InitConfigOnce();
		return g_test.phase == TestPhase::WaitingStart;
	}

	void RequestNetStop() noexcept
	{
		// Strictly atomic stop signal only: never read/write non-atomic m_transport / m_cfg
		// fields from the GUI thread while OSSched[core=0] is still running.
		g_net.RequestStop();
	}

	void PrepareShutdownBeforeTitleStop()
	{
		CancelBoundaryWaits();
		// Signal strictly atomic stop flag FIRST so OSSched[core=0] exits any net stall
		// immediately, WITHOUT calling SendDisconnectBurstOnly(), DisengageGameplayMatchRollback(),
		// TCL::Rollback_WaitGpuIdle(), or g_cow.Shutdown() while guest threads and GPU are live.
		RequestNetStop();
		coreinit::ScopedParallelCore2Pause pauseCore2;
		OnlinePlugin::PrepareShutdownBeforeTitleStop();
	}

	void OnTitleStarted() noexcept
	{
		std::lock_guard lk(g_boundaryCvMtx);
		g_boundaryShuttingDown.store(false, std::memory_order_release);
		g_spectatePacingTimer.ResetCancel();
	}

	static void FlushActiveNetSummaryIfNeeded() noexcept
	{
		const bool isConn = g_net.IsConnected();
		const uint64_t framesSim = g_net.Stats().framesSimulated;
		if (ShouldFlushRollbackSummaryOnTeardown(isConn, framesSim, /*alreadyLoggedForMatch=*/false))
			g_net.LogSummary();
	}

	void OnTitleStopped() noexcept
	{
		// Safe teardown strictly AFTER OSSchedulerEnd() and Latte_Stop() (zero live guest
		// threads, never calls TCL::Rollback_WaitGpuIdle() on a live or stopped GPU), and
		// BEFORE DestroyMemorySpace() unmaps guest RAM so CowTracker::Shutdown() restores
		// page protections and removes its VEH handler cleanly.
		CancelBoundaryWaits();
		const bool pauseCore2 = coreinit::__CemuIsParallelCore2();
		if (pauseCore2)
		{
			try
			{
				coreinit::PauseParallelCore2();
			}
			catch (...)
			{
			}
		}
		LatteRenderTarget_ResetLastTvFrame();
		g_replayCtrlCv.notify_all();
		ResetReplayHostAudioMute();
		g_replayKeyframes.Shutdown();
		FlushActiveNetSummaryIfNeeded();
		(void)g_net.SendDisconnectBurstOnly();
		g_net.SetPostMatchStallTimeoutMs(0u);
		g_net.CancelPreMatchAsync();
		if (g_audioClockPacer.IsInitialized())
			g_audioClockPacer.Disarm();
		ClearExcludedAudioThreadsCache();
		SyncHostAudioOnlineRollbackMode(false);
		SyncHostAudioSlowPaceRate(1.0);
		nsyshid::GameCubeAdapterDevice::StopAllHostRumble();
		g_prevRenderedHostMarker = 0;
		g_gameplayLocalMatch = false;
		g_gameplayLocalMatchAtomic.store(false, std::memory_order_release);
		g_gameplayLocalJustEngaged = false;
		g_replayLastSeekRepaintNs = 0;
		g_replayPendingMatchSwitchAtomic.store(false, std::memory_order_release);
		g_sessionRunning.store(false, std::memory_order_release);
		g_replayPlaybackActiveAtomic.store(false, std::memory_order_release);
		g_replayPlaybackPortsMaskAtomic.store(0u, std::memory_order_release);
		g_replayPlaybackGcMaskAtomic.store(0u, std::memory_order_release);
		SetSpectatePlayback(false, 0u, 0u, {});
		SetParallelCore2AudioActive(false);
		SetPreFrameZeroRollbackIsolationActive(false);
		g_resimulating.store(false, std::memory_order_release);
		if (coreinit::__CemuIsParallelCore2() && coreinit::OSIsSchedulerActive())
		{
			try
			{
				coreinit::Rollback_RebuildCoreRunQueueCounts();
			}
			catch (...)
			{
			}
		}
		g_lastMatchRamHashAtomic.store(0, std::memory_order_release);
		g_hasActiveNetOp = false;
		g_activeNetRollbackDepth = 0u;
		g_netOps.clear();
		g_netOpCursor = 0;
		ClearHistory();
		if (g_cow.IsArmed())
			g_cow.Shutdown();
		if (g_active.load(std::memory_order_acquire))
		{
			PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
			g_active.store(false, std::memory_order_seq_cst);
		}
		coreinit::SetSingleThreadSchedulerBypass(false);
		if (pauseCore2)
		{
			try
			{
				coreinit::ResumeParallelCore2();
			}
			catch (...)
			{
			}
		}
	}

	void ShutdownAll()
	{
		CancelBoundaryWaits();
		g_net.RequestStop();
		coreinit::ScopedParallelCore2Pause pauseCore2;
		// Flush active match summaries ONCE before OnlinePlugin::Shutdown() detaches the
		// active transport adapter (Rollback::SetTransportAdapter(nullptr)).
		FlushActiveNetSummaryIfNeeded();
		OnlinePlugin::Shutdown();
		OnTitleStopped();
		g_baseRam.Clear();
		g_net.Shutdown();
		RollbackHarness::Shutdown();
		BrawlOnline::Shutdown();
	}

	void NotifyHostAudioTransitionFade()
	{
		std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
		if (g_tvAudio)
			g_tvAudio->NotifyTransitionFade();
		if (g_padAudio)
			g_padAudio->NotifyTransitionFade();
	}

	bool CaptureBaseSnapshot(int32_t coreIndex)
	{
		if (LaunchSettings::IsTrainingModpackLaunch())
			return false;
		NotifyHostAudioTransitionFade();
		coreinit::ScopedParallelCore2Pause pauseCore2;
		const uint64_t t0 = NowNs();
		// Freeze virtual clock and async host VSync/AX timers BEFORE draining GPU and copying RAM/HLE,
		// otherwise LatteThread / host timers can mutate flip counters or queues mid-capture.
		const bool wasActive = g_active.load(std::memory_order_relaxed);
		const uint64_t nowCycles = wasActive
			? g_virtualCycles.load(std::memory_order_relaxed)
			: PPCTimer_getFromRDTSC();
		if (!wasActive)
		{
			g_virtualCycles.store(nowCycles, std::memory_order_relaxed);
			g_nextVsyncCycle = nowCycles + kVsyncPeriodCycles;
			g_nextAxCycle = nowCycles + kAxPeriodCycles;
			g_active.store(true, std::memory_order_seq_cst);
		}
		struct ScopedRestoreActive
		{
			bool restore = false;
			~ScopedRestoreActive()
			{
				if (restore)
				{
					PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
					g_active.store(false, std::memory_order_seq_cst);
				}
			}
		} restoreActiveGuard{ !wasActive };

		LatteTiming_WaitHostVsyncIdle();
		TCL::Rollback_WaitGpuIdle();
		(void)LatteAsyncCommands_waitCommandProcessorIdleSync(2000u);
		// Drain in-flight host IOSU async IPC (e.g. FSAIoThread / SaveStorage / nuscFileAsyncRequest)
		// BEFORE capturing HLE and BaseSnapshot RAM so no mid-flight descriptor is baked into BaseSnapshot.
		const auto ipcQuiesce = coreinit::IPC_QuiesceForSnapshot(std::chrono::milliseconds(2000), /*advanceEpoch=*/false);
		if (!ipcQuiesce.quiesced)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] Warning: CaptureBaseSnapshot IPC quiesce timed out after {:.2f} ms (inFlight={}, deliveries={})",
				ipcQuiesce.waitedMs, ipcQuiesce.remainingInFlight, ipcQuiesce.remainingDeliveries);
		}
		else if (ipcQuiesce.waitedMs >= 0.5)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] CaptureBaseSnapshot drained in-flight IOSU IPC in {:.2f} ms",
				ipcQuiesce.waitedMs);
		}
		RollbackGameOpt::OnRollbackArmed();
		if (PoyoBridge::IsEnabled())
		{
			PoyoBridge::WaitForPrecompile();
			PoyoBridge::InstallResimSkipHooks();
		}

		g_baseHle = FrameSnapshot{};
		g_baseHle.simFrame = 0;
		g_baseHle.coreIndex = coreIndex;
		g_baseHle.virtualCycles = nowCycles;
		g_baseHle.nextVsyncCycle = g_nextVsyncCycle;
		g_baseHle.nextAxCycle = g_nextAxCycle;
		g_baseHle.decStart = ppcMainThreadDECCycleStart;
		g_baseHle.decValue = ppcMainThreadDECCycleValue;
		g_baseHle.cyclesSince2000Timer = ppcCyclesSince2000TimerClock;

		bool ok = false;
		try
		{
			// Always capture /dev/fsa state before arming IPC_ScopedRamSnapshotBarrier so an
			// in-flight FSAIoThread holding s_fsaRollbackMutex can never invert lock order,
			// while keeping live listeners off guest RAM during non-FSA HLE and BaseRAM copy.
			ExecuteDeadlockFreeSnapshotCapture(
				[&]() { CaptureFsaHleBlob(g_baseHle); },
				[&]() {
					coreinit::IPC_ScopedRamSnapshotBarrier ipcRamBarrier;
					CaptureNonFsaHleBlobs(g_baseHle);
					ok = g_baseRam.Capture(memory_base, CollectWritableSpans());
				});
		}
		catch (const std::bad_alloc& e)
		{
			g_baseHle = FrameSnapshot{};
			cemuLog_log(LogType::Force, "[RollbackBase] CaptureBaseSnapshot failed: out of memory ({}) - close background apps or expand system pagefile", e.what());
			ok = false;
		}
		catch (const std::exception& e)
		{
			g_baseHle = FrameSnapshot{};
			cemuLog_log(LogType::Force, "[RollbackBase] CaptureBaseSnapshot failed with exception: {}", e.what());
			ok = false;
		}
		if (restoreActiveGuard.restore)
		{
			PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
			g_active.store(false, std::memory_order_seq_cst);
			restoreActiveGuard.restore = false;
		}
		if (!ok)
			return false;

		const double ms = static_cast<double>(NowNs() - t0) / 1e6;
		cemuLog_log(LogType::Force, "[RollbackBase] Captured immutable BaseSnapshot in {:.2f} ms ({} non-zero pages, {:.1f} MiB, threads={} B)",
			ms, g_baseRam.SavedPageCount(), static_cast<double>(g_baseRam.SavedBytes()) / (1024.0 * 1024.0),
			coreinit::Rollback_GetThreadsSnapshotBytes(g_baseHle.threadsSnap));
		return true;
	}

	bool TryGetMappedHostGcPadAt(GameCube::Clock::time_point due, GameCube::PadStatus& outPad,
	                             uint32_t* rawMappedVpadOut) noexcept
	{
		PadInput pad{};
		if (!g_net.TryGetMappedPadAt(due, pad) || !pad.hasRawGC)
			return false;
		if (auto& sfRt = GetSubframeSelfTestRuntime(); sfRt.armed.load(std::memory_order_acquire)) [[unlikely]]
			sfRt.core.NoteMappedHistoryHit();
		outPad = pad.rawGC;
		if (rawMappedVpadOut)
			*rawMappedVpadOut = pad.rawMappedVpadButtons;
		return true;
	}

	void SetTransportAdapter(ITransportAdapter* adapter) noexcept
	{
		EnsureMappedSamplerWired();
		g_net.SetTransportAdapter(adapter);
	}

	bool HasBaseSnapshot()
	{
		return g_baseRam.IsValid();
	}

	bool RestoreBaseSnapshot(int32_t& coreIndex)
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		if (!g_baseRam.IsValid())
			return false;

		// Freeze virtual clock and async host VSync/AX timers BEFORE draining GPU and rewinding
		// bulk guest RAM/HLE (mirroring CaptureBaseSnapshot()), with an RAII guard that restores
		// g_active = false + PPCTimer continuity if restore fails before commit.
		// Otherwise LatteThread fires LatteTiming_signalVsync() -> g_vsyncThreadQueue wakeup
		// concurrently with g_baseRam.Restore(), corrupting guest wait/run queues and deadlocking
		// CSS Frame 1 after exiting PracticeScene.
		const bool wasActive = g_active.load(std::memory_order_relaxed);
		const uint64_t preRestoreCycles = wasActive
			? g_virtualCycles.load(std::memory_order_relaxed)
			: PPCTimer_getFromRDTSC();
		if (!wasActive)
		{
			g_virtualCycles.store(preRestoreCycles, std::memory_order_relaxed);
			g_nextVsyncCycle = preRestoreCycles + kVsyncPeriodCycles;
			g_nextAxCycle = preRestoreCycles + kAxPeriodCycles;
		}
		ScopedBaseRestoreActiveFreeze restoreActiveGuard(
			g_active,
			wasActive,
			[]() noexcept {
				PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
			});

		g_audioClockPacer.Disarm();
		ClearExcludedAudioThreadsCache();
		SyncHostAudioOnlineRollbackMode(false);
		SyncHostAudioSlowPaceRate(1.0);
		ResetReplayHostAudioMute();
		NotifyHostAudioTransitionFade();
		g_replayKeyframes.Shutdown();
		VulkanShaderObs::ClearMatchResultEntered();
		VulkanShaderObs::SetInMatchCombatWindow(false);
		(void)SnapshotAndResetMatchPerfTelemetry();
		OnlinePlugin::OnRollbackMatchEnd();
		const uint64_t t0 = NowNs();
		// Stop any active per-match CoW tracker before restoring the base RAM image.
		g_gameplayLocalMatch = false;
		g_gameplayLocalMatchAtomic.store(false, std::memory_order_release);
		g_sessionRunning.store(false, std::memory_order_release);
		g_resimulating.store(false, std::memory_order_release);
		g_spectateLastPacedNs.store(0, std::memory_order_release);
		g_spectateResetPacerAtomic.store(true, std::memory_order_release);
		if (coreinit::__CemuIsParallelCore2())
			coreinit::Rollback_RebuildCoreRunQueueCounts();
		g_hasActiveNetOp = false;
		g_activeNetRollbackDepth = 0u;
		g_netOps.clear();
		g_netOpCursor = 0;
		ClearHistory();
		if (g_cow.IsArmed())
			g_cow.Shutdown();

		// Wait for any in-flight host-driven VSync callback that entered before g_active=true.
		LatteTiming_WaitHostVsyncIdle();

		// Drain async GPU work (aborting pending draws of the abandoned frame), then wait on a
		// top-level LatteCP empty-ringbuffer idle barrier so Match 2+ free-running indirect
		// command buffers, IT_MEM_WRITE, IT_EVENT_WRITE_EOP, and any in-flight timed VSync on
		// LatteThread have 100% retired before g_baseRam.Restore() rewrites guest RAM.
		TCL::Rollback_WaitGpuIdle(true);
		const bool gpuThreadActiveBeforeDrain = Latte_IsGpuThreadActive();
		const bool gpuCpDrained = LatteAsyncCommands_waitCommandProcessorIdleSync(2000u);
		if (gpuThreadActiveBeforeDrain && !gpuCpDrained)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] Warning: RestoreBaseSnapshot LatteCP idle drain timed out or interrupted");
		}
		g_prevRenderedHostMarker = 0;

		// Drain in-flight host IOSU async IPC and advance the IPC snapshot epoch BEFORE
		// rewinding guest RAM so late pre-restore responses cannot race g_baseRam.Restore()
		// or trip IPCDriver_HandleResponse on descriptors rewound to IsAllocated=0.
		const auto ipcQuiesce = coreinit::IPC_QuiesceForSnapshot(std::chrono::milliseconds(2000), /*advanceEpoch=*/true);
		if (!ipcQuiesce.quiesced)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] Warning: RestoreBaseSnapshot IPC quiesce timed out after {:.2f} ms (inFlight={}, deliveries={}, epoch={})",
				ipcQuiesce.waitedMs, ipcQuiesce.remainingInFlight, ipcQuiesce.remainingDeliveries, ipcQuiesce.newEpoch);
		}
		else if (ipcQuiesce.waitedMs >= 0.5)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] RestoreBaseSnapshot drained in-flight IOSU IPC in {:.2f} ms (epoch={})",
				ipcQuiesce.waitedMs, ipcQuiesce.newEpoch);
		}

		size_t restoredPages = 0;
		size_t zeroedPages = 0;
		try
		{
			coreinit::IPC_ScopedRamSnapshotBarrier ipcRamBarrier;
			if (!g_baseRam.Restore(memory_base, &restoredPages, &zeroedPages))
				return false;
		}
		catch (const std::bad_alloc& e)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] RestoreBaseSnapshot failed: out of memory ({})", e.what());
			return false;
		}
		catch (const std::exception& e)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] RestoreBaseSnapshot failed with exception: {}", e.what());
			return false;
		}
		// Guest RAM (including the entire NUSound2 heap) just rewound back to CSS BaseSnapshot:
		// discard all Match-N post-match stop queues & pins without touching CSS heap refcounts.
		OnlinePlugin::OnRollbackBaseSnapshotRestored();

		// Invalidate Latte GPU texture, buffer, and index caches on the Latte GPU thread
		// right after rewinding bulk MEM2 pages (e.g. exiting PracticeScene waiting room back
		// to CSS) so restored guest scenes never sample stale textures/VBs at reused physical
		// addresses (#323).
		const bool gpuThreadActiveBeforeInv = Latte_IsGpuThreadActive();
		const bool gpuCachesInvalidated = LatteAsyncCommands_invalidateGpuCachesSync(2000u);
		if (gpuThreadActiveBeforeInv && !gpuCachesInvalidated)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] Warning: RestoreBaseSnapshot GPU cache invalidation timed out or interrupted");
		}

		g_simFrame = 0;
		g_simFrameAtomic.store(0, std::memory_order_release);
		g_lastMatchRamHashAtomic.store(0, std::memory_order_release);
		ResetNonGcPadMonotonicHistory();
		SetCurrentFrameDueNs(0LL);
		ResetPresentedFrameTimings();
		ResetLiveFrameGpuSwapTracking();
		g_activeLiveFrameDueNs = 0LL;
		g_activeLiveCpuThrottleSlackNs = 0LL;
		ResetDelayedLocalMappedVpadHold();
		nsyshid::GameCubeAdapterDevice::StopAllHostRumble();
		if (auto c = InputManager::instance().get_vpad_controller(0))
			c->clear_rumble();
		for (int i = 0; i < InputManager::kMaxWPADControllers; ++i)
			if (auto w = InputManager::instance().get_wpad_controller(i))
				w->stop_rumble();
		coreIndex = g_baseHle.coreIndex;
		g_virtualCycles.store(g_baseHle.virtualCycles, std::memory_order_relaxed);
		g_nextVsyncCycle = g_baseHle.nextVsyncCycle;
		g_nextAxCycle = g_baseHle.nextAxCycle;
		g_lastAllowedAxCycle = g_baseHle.virtualCycles;
		g_audioClockPacer.Reset(NowNs());
		ppcMainThreadDECCycleStart = g_baseHle.decStart;
		ppcMainThreadDECCycleValue = g_baseHle.decValue;
		ppcCyclesSince2000TimerClock = g_baseHle.cyclesSince2000Timer;
		g_active.store(true, std::memory_order_seq_cst);
		restoreActiveGuard.Commit();
		coreinit::SetSingleThreadSchedulerBypass(!coreinit::__CemuIsMulticoreMode());
		RestoreHleBlobs(g_baseHle);

		const double ms = static_cast<double>(NowNs() - t0) / 1e6;
		cemuLog_log(LogType::Force, "[RollbackBase] Restored BaseSnapshot in {:.2f} ms (restoredPg={}, zeroedPg={}, cpDrain={}, gpuInv={}, vcyc={})",
			ms, restoredPages, zeroedPages, gpuCpDrained ? 1 : 0, gpuCachesInvalidated ? 1 : 0, g_baseHle.virtualCycles);
		return true;
	}

	bool EngageGameplayMatchRollback(int32_t coreIndex, bool startNetSession)
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		bool isReplayStart = false;
		if (!startNetSession)
		{
			std::lock_guard lk(g_replayPlayMtx);
			isReplayStart = g_replayPlaybackActive;
		}
		const bool isSpectateStart = !startNetSession &&
			g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire);
		SyncHostAudioOnlineRollbackMode(
			ShouldBypassHostAudioAutoSlowPace(startNetSession, isReplayStart, isSpectateStart));
		SyncHostAudioSlowPaceRate(1.0);
		NotifyHostAudioTransitionFade();
		TCL::Rollback_WaitGpuIdle();
		(void)LatteAsyncCommands_waitCommandProcessorIdleSync(2000u);
		coreinit::IPC_QuiesceForSnapshot(std::chrono::milliseconds(2000), /*advanceEpoch=*/false);
		RollbackGameOpt::OnRollbackArmed();
		if (PoyoBridge::IsEnabled())
		{
			PoyoBridge::WaitForPrecompile();
			PoyoBridge::InstallResimSkipHooks();
		}
		if (g_cow.IsArmed())
			g_cow.Shutdown();
		ClearHistory();

		if (!g_active.load(std::memory_order_relaxed))
		{
			const uint64_t nowCycles = PPCTimer_getFromRDTSC();
			g_virtualCycles.store(nowCycles, std::memory_order_relaxed);
			g_nextVsyncCycle = nowCycles + kVsyncPeriodCycles;
			g_nextAxCycle = nowCycles + kAxPeriodCycles;
			g_active.store(true, std::memory_order_seq_cst);
		}
		coreinit::SetSingleThreadSchedulerBypass(!coreinit::__CemuIsMulticoreMode());

		const bool isGameplayMode = OnlinePlugin::IsGameplayRollbackEnabled();
		const bool wantRollbackFreeAudio = startNetSession && g_net.IsConfigured() && isGameplayMode;
		OnlinePlugin::OnRollbackMatchBegin(isGameplayMode, !wantRollbackFreeAudio, GetAxIstThreadGuestVa());
		if (OnlinePlugin::IsRollbackFreeAudioActive())
		{
			g_audioClockPacer.Reset(NowNs());
			g_lastAllowedAxCycle = g_virtualCycles.load(std::memory_order_relaxed);
			SyncExcludedAudioThreadsCache();
		}
		else
		{
			g_audioClockPacer.Disarm();
			ClearExcludedAudioThreadsCache();
		}

		if (!isReplayStart && !isSpectateStart)
		{
			size_t cowPages = 0;
			try
			{
				cowPages = g_cow.Init(memory_base, CollectWritableSpans());
			}
			catch (const std::bad_alloc& e)
			{
				cemuLog_log(LogType::Force, "[Rollback] EngageGameplayMatchRollback CoW init failed: out of memory ({})", e.what());
				cowPages = 0;
			}
			catch (const std::exception& e)
			{
				cemuLog_log(LogType::Force, "[Rollback] EngageGameplayMatchRollback CoW init failed: {}", e.what());
				cowPages = 0;
			}
			if (cowPages == 0)
			{
				SyncHostAudioOnlineRollbackMode(false);
				OnlinePlugin::OnRollbackMatchEnd();
				return false;
			}
		}

		g_simFrame = 0;
		g_simFrameAtomic.store(0, std::memory_order_release);
		g_replayLastSeekRepaintNs = 0;
		g_replayPendingMatchSwitchAtomic.store(false, std::memory_order_release);
		g_resimulating.store(false, std::memory_order_release);
		g_spectateLastPacedNs.store(0, std::memory_order_release);
		g_spectateResetPacerAtomic.store(true, std::memory_order_release);
		g_spectatePacingTimer.ResetCancel();
		g_activeNetRollbackDepth = 0u;
		g_prevRenderedHostMarker = 0;
		g_net.SetPostMatchStallTimeoutMs(0u);
		ResetDelayedLocalMappedVpadHold();

		if (startNetSession && g_net.IsConfigured())
		{
			ClearReplayRecording();
			uint64_t ramHash0 = 0;
			uint64_t thrHash0 = 0;
			if (OnlinePlugin::IsGameplayRollbackEnabled())
			{
				OnlinePlugin::ReseedMatchPrngNow();
				ramHash0 = static_cast<uint64_t>(OnlinePlugin::ComputeGameplayChecksum(0));
				thrHash0 = 0ULL;
			}
			else
			{
				ramHash0 = g_cow.GetRamXorHash();
				thrHash0 = coreinit::Rollback_HashThreads();
			}
			EnsureMappedSamplerWired();
			ResetNonGcPadMonotonicHistory();
			SetCurrentFrameDueNs(0LL);
			if (!g_net.StartSession(ramHash0, thrHash0))
			{
				SyncHostAudioOnlineRollbackMode(false);
				OnlinePlugin::OnRollbackMatchEnd();
				g_cow.Shutdown();
				return false;
			}
			g_gameplayLocalMatch = false;
			g_gameplayLocalMatchAtomic.store(false, std::memory_order_release);
			g_sessionRunning.store(true, std::memory_order_release);
			SetParallelCore2AudioActive(
				coreinit::__CemuIsParallelCore2() &&
				!g_replayPlaybackActiveAtomic.load(std::memory_order_acquire) &&
				!g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire));
			if (coreinit::__CemuIsParallelCore2())
				coreinit::Rollback_RebuildCoreRunQueueCounts();
			VulkanShaderObs::ClearMatchResultEntered();
			VulkanShaderObs::SetInMatchCombatWindow(false);
			{
				std::lock_guard lk(g_matchPerfMtx);
				g_matchPerf.ArmForMatch(g_parallelCore2AudioActive.load(std::memory_order_acquire));
				g_lastMatchPerf = MatchPerfTelemetry{};
				g_hasLastMatchPerf.store(false, std::memory_order_release);
				g_matchPerfSpeculativePaused.store(false, std::memory_order_release);
				g_matchPerfArmed.store(true, std::memory_order_release);
			}
		}
		else
		{
			ResetMatchPerfTelemetry();
			VulkanShaderObs::ClearMatchResultEntered();
			VulkanShaderObs::SetInMatchCombatWindow(false);
			bool isReplay = false;
			{
				std::lock_guard lk(g_replayPlayMtx);
				isReplay = g_replayPlaybackActive;
				if (g_replayPlaybackActive)
				{
					g_replayPlaybackMismatches = 0;
					g_replayPaused = false;
					g_replayPausedBeforeSeek = false;
					g_replaySeeking = false;
					g_replaySeekFromFrame = -1;
					g_replayPlaybackStopFrame = g_replayPlaybackOpts.playbackStopFrame;
					g_replayRenderSegmentOpen = false;
					g_replayRenderSegmentDoneAtomic.store(false, std::memory_order_release);
					g_replayRenderAudioTickAtomic.store(0u, std::memory_order_release);
					{
						std::lock_guard tlk(g_replayRenderTickMtx);
						g_replayRenderVideoTickQueue.clear();
					}
					g_replayReachedEnd = false;
					g_replayExitRequested = false;
					g_replayPendingSteps = 0;
					g_replaySpeed = 1.0f;
					g_replayLastPacedNs = NowNs();
					g_replayLastSeekRepaintNs = 0;
					g_replayCtrlQueue.clear();
				}
			}
			const bool isSpectate = g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire);
			if ((isReplay || isSpectate) && OnlinePlugin::IsGameplayRollbackEnabled())
				OnlinePlugin::ReseedMatchPrngNow();
			if (isReplay)
			{
				try
				{
					FrameSnapshot s0 = TakeSnapshotSlot();
					FillSnapshotTiming(s0, coreIndex);
					g_replayKeyframes.Reset(CollectWritableSpans(), [](int32_t droppedFrame) {
#if defined(ENABLE_4GLORY_PLUGIN)
						std::lock_guard lk(g_replayPlayMtx);
						g_replayCursor.erase_keyframe(droppedFrame);
#else
						(void)droppedFrame;
#endif
					});
					if (g_replayKeyframes.CaptureWithRamGuard(0, memory_base, std::move(s0),
					    [&](FrameSnapshot& hle, const std::function<void()>& scanRam) {
						    ExecuteDeadlockFreeSnapshotCapture(
							    [&]() { CaptureFsaHleBlob(hle); },
							    [&]() {
								    coreinit::IPC_ScopedRamSnapshotBarrier ipcRamBarrier(std::chrono::milliseconds(50));
								    CaptureNonFsaHleBlobs(hle);
								    scanRam();
							    });
					    }))
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						std::lock_guard lk(g_replayPlayMtx);
						g_replayCursor.record_keyframe(0);
#endif
					}
				}
				catch (const std::exception& e)
				{
					cemuLog_log(LogType::Force, "[Smash4Replay] Initial frame-0 keyframe capture degraded cleanly: {}", e.what());
				}
				catch (...)
				{
					cemuLog_log(LogType::Force, "[Smash4Replay] Initial frame-0 keyframe capture degraded cleanly (unknown exception)");
				}
				// Arm initial seek if --replay-start-frame > 0.
				{
					std::lock_guard lk(g_replayPlayMtx);
					if (g_replayPlaybackOpts.startFrame > 0)
					{
						ReplayCtrlCmd cmd{};
						cmd.kind = ReplayCtrlCmdKind::SeekToFrame;
						cmd.intArg = g_replayPlaybackOpts.startFrame;
						g_replayCtrlQueue.push_back(cmd);
					}
				}
			}
			else if (!isSpectate)
			{
				FrameSnapshot s0 = TakeSnapshotSlot();
				CaptureSnapshot(s0, coreIndex, false);
				g_history.push_back(std::move(s0));
			}
			if (!isReplay && !isSpectate && g_test.phase == TestPhase::WaitingStart)
			{
				g_gameplayLocalMatch = false;
				g_gameplayLocalMatchAtomic.store(false, std::memory_order_release);
				g_gameplayLocalJustEngaged = false;
				g_test.baseSimFrame = 0;
				g_test.phase = g_fuzz.enabled ? TestPhase::FuzzLoop : TestPhase::RunA;
				g_test.compiledAtStressStart = PoyoBridge::GetCompiledCount();
				g_sessionRunning.store(true, std::memory_order_release);
				SetParallelCore2AudioActive(
					coreinit::__CemuIsParallelCore2() &&
					!g_replayPlaybackActiveAtomic.load(std::memory_order_acquire) &&
					!g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire));
				if (coreinit::__CemuIsParallelCore2())
					coreinit::Rollback_RebuildCoreRunQueueCounts();
				cemuLog_log(LogType::Force, "[RollbackTest] Activated deterministic rollback at gameplay match start (bootFrame={}, mode={}, opt={})",
					g_bootSwapCount, g_fuzz.enabled ? (g_fuzz.noRollback ? "FUZZ_REF" : "FUZZ") : "TEST",
					RollbackGameOpt::GetActiveOptLevel());
			}
			else
			{
				g_gameplayLocalMatch = true;
				g_gameplayLocalMatchAtomic.store(true, std::memory_order_release);
				g_gameplayLocalJustEngaged = isReplay || isSpectate;
				g_sessionRunning.store(true, std::memory_order_release);
				SetParallelCore2AudioActive(
					coreinit::__CemuIsParallelCore2() &&
					!g_replayPlaybackActiveAtomic.load(std::memory_order_acquire) &&
					!g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire));
				if (coreinit::__CemuIsParallelCore2())
					coreinit::Rollback_RebuildCoreRunQueueCounts();
			}
		}
		const uint64_t initHash = g_cow.IsArmed() ? g_cow.GetRamXorHash() : 0ULL;
		g_lastMatchRamHashAtomic.store(initHash, std::memory_order_release);
		// Refresh a bounded temporary 32 ms audio warmup cushion (1 s hold, decays cleanly back
		// to 24 ms base target in <= 5 s) right as simFrame=0 begins so first-touch CoW page
		// faults during fighter intros & 3..2..1..GO! do not starve host audio.
		NotifyHostAudioRollbackBurst(AudioLatencyRing::kMaxRollbackExtraMs);
		cemuLog_log(LogType::Force, "[RollbackBase] Engaged per-match Gameplay Rollback (net={}, opt={}, ramHash0=0x{:016x})",
			startNetSession ? 1 : 0, RollbackGameOpt::GetActiveOptLevel(), initHash);
		return true;
	}

	bool StartPreMatchAsync(uint64_t timeoutMs)
	{
		return g_net.StartPreMatchAsync(timeoutMs);
	}

	PreMatchConnectState PollPreMatchAsync(uint64_t* elapsedMsOut)
	{
		return g_net.PollPreMatchAsync(elapsedMsOut);
	}

	void CancelPreMatchAsync(bool sendDisconnectBurst)
	{
		g_net.CancelPreMatchAsync(sendDisconnectBurst);
	}

	void DisengageGameplayMatchRollback(bool preserveTransport, bool sendDisconnectBurst)
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		g_net.SetPostMatchStallTimeoutMs(0u);
		if (!preserveTransport)
			g_net.CancelPreMatchAsync(sendDisconnectBurst);
		if (g_audioClockPacer.IsInitialized())
		{
			cemuLog_log(LogType::Force,
				"[RollbackAudio] ClockPacer summary: allowed={} suppressed={} fenceOverrides={}",
				g_audioClockPacer.TicksAllowed(),
				g_audioClockPacer.TicksSuppressed(),
				g_audioClockPacer.FenceOverrides());
			g_audioClockPacer.Disarm();
		}
		ClearExcludedAudioThreadsCache();
		SyncHostAudioOnlineRollbackMode(false);
		SyncHostAudioSlowPaceRate(1.0);
		ResetReplayHostAudioMute();
		NotifyHostAudioTransitionFade();
		{
			std::lock_guard lk(g_replayPlayMtx);
			g_replayPlaybackActive = false;
			g_replayPlaybackActiveAtomic.store(false, std::memory_order_release);
			g_replayPlaybackPortsMaskAtomic.store(0u, std::memory_order_release);
			g_replayPlaybackGcMaskAtomic.store(0u, std::memory_order_release);
			g_replayPaused = false;
			g_replaySeeking = false;
			g_replayLastSeekRepaintNs = 0;
			g_replayCtrlQueue.clear();
		}
		ClearActiveRollbackSlotPadTypes();
		padscore::OnVirtualRollbackKpadEnded();
		g_replayCtrlCv.notify_all();
		g_replayKeyframes.Shutdown();
		LatteAsyncCommands_requestResetLastTvFrame();
		VulkanShaderObs::ClearMatchResultEntered();
		VulkanShaderObs::SetInMatchCombatWindow(false);
		(void)SnapshotAndResetMatchPerfTelemetry();
		OnlinePlugin::OnRollbackMatchEnd();
		FlushActiveNetSummaryIfNeeded();
		g_net.StopSession(preserveTransport, sendDisconnectBurst);
		ResetNonGcPadMonotonicHistory();
		SetCurrentFrameDueNs(0LL);
		ResetPresentedFrameTimings();
		ResetLiveFrameGpuSwapTracking();
		g_activeLiveFrameDueNs = 0LL;
		g_activeLiveCpuThrottleSlackNs = 0LL;
		ResetDelayedLocalMappedVpadHold();
		nsyshid::GameCubeAdapterDevice::StopAllHostRumble();
		if (auto c = InputManager::instance().get_vpad_controller(0))
			c->clear_rumble();
		for (int i = 0; i < InputManager::kMaxWPADControllers; ++i)
			if (auto w = InputManager::instance().get_wpad_controller(i))
				w->stop_rumble();
		TCL::Rollback_WaitGpuIdle(true);
		coreinit::IPC_QuiesceForSnapshot(std::chrono::milliseconds(500), /*advanceEpoch=*/false);
		g_prevRenderedHostMarker = 0;
		g_gameplayLocalMatch = false;
		g_gameplayLocalMatchAtomic.store(false, std::memory_order_release);
		g_gameplayLocalJustEngaged = false;
		g_sessionRunning.store(false, std::memory_order_release);
		SetSpectatePlayback(false, 0u, 0u, {});
		SetParallelCore2AudioActive(false);
		SetPreFrameZeroRollbackIsolationActive(false);
		g_resimulating.store(false, std::memory_order_release);
		if (coreinit::__CemuIsParallelCore2())
			coreinit::Rollback_RebuildCoreRunQueueCounts();
		g_lastMatchRamHashAtomic.store(0, std::memory_order_release);
		g_hasActiveNetOp = false;
		g_activeNetRollbackDepth = 0u;
		g_netOps.clear();
		g_netOpCursor = 0;
		ClearHistory();
		if (g_cow.IsArmed())
			g_cow.Shutdown();
		if (g_active.load(std::memory_order_acquire))
		{
			PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
			g_active.store(false, std::memory_order_seq_cst);
		}
		coreinit::SetSingleThreadSchedulerBypass(false);
		cemuLog_log(LogType::Force, "[RollbackBase] Disengaged per-match Gameplay Rollback (net stopped, CoW disarmed, free-running menus)");
	}

	uint64_t GetCurrentMatchRamHash()
	{
		if (!g_cow.IsArmed())
			return 0;
		return g_cow.HashResidentRam();
	}

	uint64_t GetCachedMatchRamHash()
	{
		return g_lastMatchRamHashAtomic.load(std::memory_order_acquire);
	}

	NetHudMetrics GetNetHudMetrics()
	{
		NetHudMetrics m = g_net.BuildNetHudMetrics();
		const uint64_t simAtomic = g_simFrameAtomic.load(std::memory_order_acquire);
		if (simAtomic > m.simFrame)
			m.simFrame = simAtomic;
		return m;
	}

	void ResetMatchPerfTelemetry() noexcept
	{
		std::lock_guard lk(g_matchPerfMtx);
		g_matchPerfArmed.store(false, std::memory_order_release);
		g_matchPerfSpeculativePaused.store(false, std::memory_order_release);
		g_matchPerf.Reset();
		g_lastMatchPerf = MatchPerfTelemetry{};
		g_hasLastMatchPerf.store(false, std::memory_order_release);
	}

	void SetMatchPerfSpeculativePaused(bool paused) noexcept
	{
		std::lock_guard lk(g_matchPerfMtx);
		if (!g_matchPerfArmed.load(std::memory_order_acquire))
		{
			g_matchPerfSpeculativePaused.store(false, std::memory_order_release);
			return;
		}
		g_matchPerfSpeculativePaused.store(paused, std::memory_order_release);
		g_matchPerf.SetSpeculativePaused(paused);
	}

	bool IsMatchPerfArmed() noexcept
	{
		return g_matchPerfArmed.load(std::memory_order_acquire);
	}

	bool IsMatchPerfSpeculativePaused() noexcept
	{
		return g_matchPerfSpeculativePaused.load(std::memory_order_acquire);
	}

	MatchPerfTelemetry SnapshotAndResetMatchPerfTelemetry() noexcept
	{
		std::lock_guard lk(g_matchPerfMtx);
		g_matchPerfSpeculativePaused.store(false, std::memory_order_release);
		if (!g_matchPerfArmed.exchange(false, std::memory_order_acq_rel))
			return g_lastMatchPerf;
		g_matchPerf.CancelPendingFrameAndBurst();
		MatchPerfTelemetry snap = g_matchPerf.Snapshot();
		const LivePresentTelemetrySnapshot livePresent = SnapshotLivePresentTelemetry();
		snap.liveSimFrames = livePresent.liveSimFrames;
		snap.liveSwapsPresented = livePresent.liveSwapsPresented;
		snap.liveSwapsAborted = livePresent.liveSwapsAborted;
		snap.presentHoldNegElapsed = livePresent.presentHoldNegElapsed;
		snap.presentIntervalSamples = livePresent.presentIntervalSamples;
		snap.presentP50Ms = livePresent.presentIntervalP50Ms;
		snap.presentP95Ms = livePresent.presentIntervalP95Ms;
		snap.presentP99Ms = livePresent.presentIntervalP99Ms;
		g_matchPerf.Reset();
		g_lastMatchPerf = snap;
		g_hasLastMatchPerf.store(true, std::memory_order_release);
		return snap;
	}

	bool GetLastMatchPerfTelemetry(MatchPerfTelemetry& out) noexcept
	{
		std::lock_guard lk(g_matchPerfMtx);
		if (!g_hasLastMatchPerf.load(std::memory_order_acquire))
			return false;
		out = g_lastMatchPerf;
		return true;
	}

	bool IsHostAudioAutoSlowPaceBypassed() noexcept
	{
		return g_lastAudioOnlineRollbackMode.load(std::memory_order_acquire);
	}

	bool IsParallelCore2AudioActive() noexcept
	{
		return g_parallelCore2AudioActive.load(std::memory_order_acquire);
	}

	void SetParallelCore2AudioActive(bool active) noexcept
	{
		g_parallelCore2AudioActive.store(active, std::memory_order_release);
	}

	void SetReplayPlayback(bool active, uint8_t portsMask, uint8_t gcSlotMask,
	                       std::vector<ReplayPlaybackFrame> frames,
	                       ReplayPlaybackOptions opts)
	{
		bool effectiveActive = active;
		try
		{
			std::lock_guard lk(g_replayPlayMtx);
			g_replayPlaybackActive = active;
			g_replayPlaybackPortsMask = portsMask;
			g_replayPlaybackGcMask = gcSlotMask;
			g_replayPlaybackOpts = std::move(opts);
			g_replayPlaybackMismatches = 0;
			g_replayPaused = false;
			g_replayPausedBeforeSeek = false;
			g_replaySeeking = false;
			g_replaySeekFromFrame = -1;
			g_replayLastSeekRepaintNs = 0;
			g_replayPlaybackStopFrame = g_replayPlaybackOpts.playbackStopFrame;
			g_replayRenderSegmentOpen = false;
			g_replayRenderSegmentDoneAtomic.store(false, std::memory_order_release);
			if (active && g_gameplayLocalMatchAtomic.load(std::memory_order_acquire))
				g_replayPendingMatchSwitchAtomic.store(true, std::memory_order_release);
			else if (!active)
				g_replayLastSeekRepaintNs = 0;
		g_replayPendingMatchSwitchAtomic.store(false, std::memory_order_release);
			g_replayRenderAudioTickAtomic.store(0u, std::memory_order_release);
			{
				std::lock_guard tlk(g_replayRenderTickMtx);
				g_replayRenderVideoTickQueue.clear();
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (active && g_replayPlaybackOpts.renderMode)
			{
				ClipRenderAudioAPI::RegisterCallbacks(
					[](const sint16* samples, uint32 frames, uint32 channels) {
						auto& rec = smash4_online::global_clip_recorder();
						if (!rec.wants_frames())
							return;
						rec.add_audio_samples_s16(
							samples,
							static_cast<size_t>(frames),
							static_cast<int>(channels),
							g_replayRenderAudioTickAtomic.load(std::memory_order_acquire));
					},
					[]() -> bool {
						return smash4_online::global_clip_recorder().has_queue_room();
					});
			}
			else if (!active)
			{
				ClipRenderAudioAPI::RegisterCallbacks(nullptr, nullptr);
			}
#endif
			g_replayReachedEnd = false;
			g_replayExitRequested = false;
			g_replayPendingSteps = 0;
			g_replaySpeed = 1.0f;
			g_replayCtrlQueue.clear();

#if defined(ENABLE_4GLORY_PLUGIN)
			const auto mode = static_cast<smash4_online::ReplayNetplayMode>(g_replayPlaybackOpts.netplayMode);
			if (active && smash4_online::replay_mode_strips_start(mode))
			{
				for (auto& pf : frames)
				{
					for (size_t s = 0; s < kMaxReplaySlots; ++s)
					{
						pf.gcInputs[s].buttons &= static_cast<uint16_t>(~GameCube::BTN_START);
						pf.inputs[s].buttons &= ~0x0008u; // VPAD Plus
						if (pf.inputs[s].hasRawKpad)
							pf.inputs[s].kpadHold &= static_cast<uint16_t>(~0x0010u); // kWPADButton_Plus
					}
				}
			}
			if (active)
			{
				smash4_online::ParsedSm4Rep synth{};
				synth.meta.netplay_mode = mode;
				synth.meta.num_players = static_cast<uint8_t>(std::clamp<int>(
					std::popcount(portsMask), 1, static_cast<int>(kMaxReplaySlots)));
				synth.meta.sync_digests.reserve(g_replayPlaybackOpts.syncDigests.size());
				for (const auto& sd : g_replayPlaybackOpts.syncDigests)
				{
					synth.meta.sync_digests.push_back(
						smash4_online::ReplaySyncDigestEntry{ sd.frame, sd.gameplayCrc32, sd.stateXxh64 });
				}
				std::sort(synth.meta.sync_digests.begin(), synth.meta.sync_digests.end(),
					[](const auto& a, const auto& b) { return a.frame_index < b.frame_index; });
				synth.frames.reserve(frames.size());
				for (const auto& pf : frames)
				{
					smash4_online::ReplayFrameRecord r{};
					r.frame_index = static_cast<int32_t>(pf.frame);
					r.gameplay_crc32 = pf.checksum;
					synth.frames.push_back(r);
				}
				g_replayCursor.load_from_parsed(std::move(synth));
				g_replayCursor.set_keyframe_interval(ReplayKeyframeRing::kIntervalFrames);
			}
			else
			{
				g_replayCursor.reset();
			}
#endif
			g_replayPlaybackFrames = std::move(frames);
			g_replayPlaybackPortsMaskAtomic.store(active ? portsMask : 0u, std::memory_order_release);
			g_replayPlaybackGcMaskAtomic.store(active ? gcSlotMask : 0u, std::memory_order_release);
			g_replayPlaybackActiveAtomic.store(active, std::memory_order_release);
		}
		catch (const std::exception& e)
		{
			cemuLog_log(LogType::Force, "[Smash4Replay] SetReplayPlayback failed cleanly: {}", e.what());
			effectiveActive = false;
			std::lock_guard lk(g_replayPlayMtx);
			g_replayPlaybackActive = false;
			g_replayPlaybackPortsMask = 0u;
			g_replayPlaybackGcMask = 0u;
			g_replayPlaybackFrames.clear();
#if defined(ENABLE_4GLORY_PLUGIN)
			g_replayCursor.reset();
#endif
			g_replayPlaybackPortsMaskAtomic.store(0u, std::memory_order_release);
			g_replayPlaybackGcMaskAtomic.store(0u, std::memory_order_release);
			g_replayPlaybackActiveAtomic.store(false, std::memory_order_release);
		}
		catch (...)
		{
			cemuLog_log(LogType::Force, "[Smash4Replay] SetReplayPlayback failed cleanly (unknown exception)");
			effectiveActive = false;
			std::lock_guard lk(g_replayPlayMtx);
			g_replayPlaybackActive = false;
			g_replayPlaybackPortsMask = 0u;
			g_replayPlaybackGcMask = 0u;
			g_replayPlaybackFrames.clear();
#if defined(ENABLE_4GLORY_PLUGIN)
			g_replayCursor.reset();
#endif
			g_replayPlaybackPortsMaskAtomic.store(0u, std::memory_order_release);
			g_replayPlaybackGcMaskAtomic.store(0u, std::memory_order_release);
			g_replayPlaybackActiveAtomic.store(false, std::memory_order_release);
		}
		if (!effectiveActive)
		{
			ClearActiveRollbackSlotPadTypes();
			padscore::OnVirtualRollbackKpadEnded();
			const bool netActive = g_net.IsConnected() && g_sessionRunning.load(std::memory_order_acquire);
			const bool spectateActive = g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire);
			SyncHostAudioOnlineRollbackMode(
				ShouldBypassHostAudioAutoSlowPace(netActive, /*isReplayPlayback=*/false, spectateActive));
			ResetReplayHostAudioMute();
			g_replayKeyframes.Shutdown();
			LatteAsyncCommands_requestResetLastTvFrame();
		}
		SetParallelCore2AudioActive(
			coreinit::__CemuIsParallelCore2() &&
			g_sessionRunning.load(std::memory_order_acquire) &&
			!effectiveActive &&
			!g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire));
		g_replayCtrlCv.notify_all();
	}

	void SetSpectatePlayback(bool active, uint8_t portsMask, uint8_t gcSlotMask,
	                         SpectatePlaybackSource source) noexcept
	{
		const bool prevActive = g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire);
		const bool needCore2Sync =
			(prevActive != active) &&
			coreinit::__CemuIsParallelCore2() &&
			g_sessionRunning.load(std::memory_order_acquire) &&
			coreinit::OSIsSchedulerActive();
		auto apply = [&]() noexcept {
			if (active)
			{
				g_spectateTargetSpeedAtomic.store(1.0f, std::memory_order_release);
				g_spectateFastForwardAtomic.store(false, std::memory_order_release);
				g_spectateSkipPresentAtomic.store(false, std::memory_order_release);
				g_spectateResetPacerAtomic.store(true, std::memory_order_release);
				g_spectateLastPacedNs.store(0, std::memory_order_release);
				g_spectatePacingTimer.ResetCancel();
				g_spectatePlaybackPortsMaskAtomic.store(portsMask, std::memory_order_release);
				g_spectatePlaybackGcMaskAtomic.store(gcSlotMask, std::memory_order_release);
				g_spectateTryGetGcInputAtomic.store(source.tryGetGcInput, std::memory_order_release);
				g_spectateTryGetPadInputAtomic.store(source.tryGetPadInput, std::memory_order_release);
				g_spectatePlaybackActiveAtomic.store(true, std::memory_order_release);
				SetParallelCore2AudioActive(false);
			}
			else
			{
				g_spectatePlaybackActiveAtomic.store(false, std::memory_order_release);
				SetParallelCore2AudioActive(
					coreinit::__CemuIsParallelCore2() &&
					g_sessionRunning.load(std::memory_order_acquire) &&
					!g_replayPlaybackActiveAtomic.load(std::memory_order_acquire));
				g_spectatePlaybackPortsMaskAtomic.store(0u, std::memory_order_release);
				g_spectatePlaybackGcMaskAtomic.store(0u, std::memory_order_release);
				g_spectateTryGetGcInputAtomic.store(nullptr, std::memory_order_release);
				g_spectateTryGetPadInputAtomic.store(nullptr, std::memory_order_release);
				g_spectateTargetSpeedAtomic.store(1.0f, std::memory_order_release);
				g_spectateFastForwardAtomic.store(false, std::memory_order_release);
				g_spectateSkipPresentAtomic.store(false, std::memory_order_release);
				g_spectateResetPacerAtomic.store(true, std::memory_order_release);
				g_spectateLastPacedNs.store(0, std::memory_order_release);
				g_resimulating.store(false, std::memory_order_release);
				ClearActiveRollbackSlotPadTypes();
				padscore::OnVirtualRollbackKpadEnded();
				try
				{
					const bool netActive = g_net.IsConnected() && g_sessionRunning.load(std::memory_order_acquire);
					const bool replayActive = g_replayPlaybackActiveAtomic.load(std::memory_order_acquire);
					SyncHostAudioOnlineRollbackMode(
						ShouldBypassHostAudioAutoSlowPace(netActive, replayActive, /*isSpectatePlayback=*/false));
				}
				catch (...)
				{
				}
			}
		};
		if (needCore2Sync)
		{
			try
			{
				coreinit::ScopedParallelCore2Pause pauseCore2;
				apply();
				coreinit::Rollback_RebuildCoreRunQueueCounts();
				return;
			}
			catch (...)
			{
			}
		}
		apply();
	}

	void SetSpectatePlaybackPacing(float targetSpeed,
	                               bool fastForward,
	                               bool skipPresent,
	                               bool resetPacer) noexcept
	{
		const float safeSpeed = (std::isfinite(targetSpeed) && targetSpeed > 0.0f)
			? std::clamp(targetSpeed, kSpectateMinPaceSpeed, kSpectateMaxPaceSpeed)
			: 1.0f;
		g_spectateTargetSpeedAtomic.store(safeSpeed, std::memory_order_release);
		g_spectateFastForwardAtomic.store(fastForward, std::memory_order_release);
		g_spectateSkipPresentAtomic.store(skipPresent, std::memory_order_release);
		if (resetPacer)
			g_spectateResetPacerAtomic.store(true, std::memory_order_release);
	}

	bool IsSpectatePlaybackActive() noexcept
	{
		return g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire);
	}

	void ResetReplayPlaybackAudioMute() noexcept
	{
		ResetReplayHostAudioMute();
	}

	bool IsReplayPlaybackActive() noexcept
	{
		return g_replayPlaybackActiveAtomic.load(std::memory_order_acquire);
	}

	void GetReplayPlaybackStats(bool& active, uint32_t& totalFrames, uint32_t& mismatches)
	{
		std::lock_guard lk(g_replayPlayMtx);
		active = g_replayPlaybackActive;
		totalFrames = static_cast<uint32_t>(g_replayPlaybackFrames.size());
		mismatches = g_replayPlaybackMismatches;
	}

	ReplayPlaybackHudState GetReplayPlaybackHudState()
	{
		ReplayPlaybackHudState st{};
		{
			std::lock_guard lk(g_replayPlayMtx);
			st.active = g_replayPlaybackActive;
			st.isCliReplay = g_replayPlaybackOpts.isCliReplay;
			st.renderMode = g_replayPlaybackOpts.renderMode;
			st.renderSegmentDone = g_replayRenderSegmentDoneAtomic.load(std::memory_order_acquire);
			st.paused = g_replayPaused;
			st.seeking = g_replaySeeking;
			st.reachedEnd = g_replayReachedEnd;
			st.exitRequested = g_replayExitRequested;
			const int32_t simF = static_cast<int32_t>(g_simFrameAtomic.load(std::memory_order_acquire));
			st.currentFrame = ((g_replayPaused || g_replayReachedEnd) && !g_replaySeeking && simF > 0)
				? (simF - 1)
				: simF;
			st.totalFrames = static_cast<uint32_t>(g_replayPlaybackFrames.size());
			st.startFrame = g_replayPlaybackOpts.startFrame;
			st.endFrame = g_replayPlaybackOpts.endFrame;
			st.seekFromFrame = g_replaySeekFromFrame;
			st.playbackStopFrame = g_replayPlaybackStopFrame;
			st.speed = g_replaySpeed;
			st.driftCount = g_replayPlaybackMismatches;
			st.replayPath = g_replayPlaybackOpts.replayPath;
			st.modLabel = g_replayPlaybackOpts.modLabel;
		}
		{
			std::lock_guard alk(g_replayAudioMuteMtx);
			st.audioMuted = g_replayAudioMuted;
		}
		st.keyframeCount = g_replayKeyframes.Count();
		st.keyframeBytes = g_replayKeyframes.Bytes();
		return st;
	}

	void ReplayControlTogglePause()
	{
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::TogglePause;
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlSetPaused(bool paused)
	{
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::SetPaused;
			cmd.boolArg = paused;
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlStepForward(int32_t frames)
	{
		if (frames <= 0)
			return;
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::StepForward;
			cmd.intArg = std::clamp<int32_t>(frames, 1, 600);
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlStepBackward(int32_t frames)
	{
		if (frames <= 0)
			return;
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::StepBackward;
			cmd.intArg = std::clamp<int32_t>(frames, 1, 600);
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlSetSpeed(float speed)
	{
		if (!std::isfinite(speed))
			return;
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::SetSpeed;
			cmd.floatArg = std::clamp(speed, 0.25f, 4.0f);
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlSeekToFrame(int32_t targetFrame)
	{
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::SeekToFrame;
			cmd.intArg = std::max<int32_t>(0, targetFrame);
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlSeekRelative(int32_t deltaFrames)
	{
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::SeekRelative;
			cmd.intArg = deltaFrames;
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlSetPlaybackStop(int32_t stopFrame)
	{
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::SetPlaybackStop;
			cmd.intArg = stopFrame;
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlStartRenderSegment(int32_t startFrame, int32_t endFrame)
	{
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (!g_replayPlaybackActive)
				return;
			g_replayRenderSegmentDoneAtomic.store(false, std::memory_order_release);
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::StartRenderSegment;
			cmd.intArg = std::max<int32_t>(0, startFrame);
			cmd.intArg2 = endFrame;
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void ReplayControlRequestExit()
	{
		{
			std::lock_guard lk(g_replayPlayMtx);
			g_replayExitRequested = true;
			ReplayCtrlCmd cmd{};
			cmd.kind = ReplayCtrlCmdKind::RequestExit;
			g_replayCtrlQueue.push_back(cmd);
		}
		g_replayCtrlCv.notify_all();
	}

	void RequestReplayMatchSwitch() noexcept
	{
		g_replayPendingMatchSwitchAtomic.store(true, std::memory_order_release);
		g_replayCtrlCv.notify_all();
	}

	bool IsReplayMatchSwitchPending() noexcept
	{
		return g_replayPendingMatchSwitchAtomic.load(std::memory_order_acquire);
	}

	void RegisterReplayHostTickCallback(void (*fn)()) noexcept
	{
		g_replayHostTickCb.store(fn, std::memory_order_release);
	}

	uint64_t ConsumeReplayRenderVideoTick() noexcept
	{
		std::lock_guard lk(g_replayRenderTickMtx);
		if (!g_replayRenderVideoTickQueue.empty())
		{
			const uint64_t t = g_replayRenderVideoTickQueue.front();
			g_replayRenderVideoTickQueue.pop_front();
			return t;
		}
		return g_replayRenderAudioTickAtomic.load(std::memory_order_acquire);
	}

	uint64_t GetCurrentReplayRenderAudioTick() noexcept
	{
		return g_replayRenderAudioTickAtomic.load(std::memory_order_acquire);
	}

	bool IsReplayRenderSegmentDone() noexcept
	{
		return g_replayRenderSegmentDoneAtomic.load(std::memory_order_acquire);
	}

	void ClearReplayRecording()
	{
		for (auto& e : g_replayRing)
			e.valid = false;
		g_replayCommittedNext = 0;
		g_replayMaxSavedFrame = 0;
		g_replayHaveSaved = false;
	}

	void FlushReplayRecording()
	{
		if (!g_replayHaveSaved)
			return;
		while (g_replayCommittedNext <= g_replayMaxSavedFrame)
		{
			auto& c = g_replayRing[g_replayCommittedNext % g_replayRing.size()];
			if (c.valid && c.frame == static_cast<uint32_t>(g_replayCommittedNext))
			{
				OnlinePlugin::OnConfirmedReplayFrame(c.frame, c.activeSlotMask, c.gcSlotMask, c.inputs, c.gcInputs, c.checksum);
				c.valid = false;
			}
			++g_replayCommittedNext;
		}
	}

	bool HasPeerDisconnected()
	{
		return g_net.HasPeerDisconnected();
	}

	void SetPostMatchStallTimeoutMs(uint32_t timeoutMs) noexcept
	{
		g_net.SetPostMatchStallTimeoutMs(timeoutMs);
	}

	size_t FlushMatchEndInputTail(uint32_t tailFrames) noexcept
	{
		return g_net.FlushMatchEndInputTail(tailFrames);
	}

	std::optional<std::string> ConfigureGameplayNetHandover(int localSlot, uint16_t localPort,
	                                                        const std::vector<GameplayNetPeer>& peers,
	                                                        int delay, bool gcMode, uint8_t gcSlotMask)
	{
		InitConfigOnce();
		std::vector<RollbackNet::HandoverPeer> np;
		np.reserve(peers.size());
		for (const auto& p : peers)
		{
			RollbackNet::HandoverPeer hp{};
			hp.slot = p.slot;
			hp.isLocal = p.isLocal;
			hp.host = p.host;
			hp.port = p.port;
			hp.host6 = p.host6;
			hp.port6 = p.port6;
			hp.name = p.name;
			hp.code = p.code;
			np.push_back(std::move(hp));
		}
		const int effectiveDelay = (delay < 0) ? GetEffectiveInputDelay() : delay;
		return g_net.ConfigureMatchHandover(localSlot, localPort, np, effectiveDelay, gcMode, gcSlotMask);
	}

	bool TryGetRollbackInput(int32_t channel, PadInput& out)
	{
		if (g_net.IsConnected() && g_hasActiveNetOp && channel >= 0 && channel < kMaxNetPlayers &&
		    (g_activeNetOp.activeSlotMask & (1u << channel)))
		{
			if (g_net.IsSlotGC(channel))
				return false;
			out = g_activeNetOp.inputs[channel];
			return true;
		}
		if (ShouldServeReplayPlaybackInput(
		        g_net.IsConnected(),
		        g_sessionRunning.load(std::memory_order_acquire),
		        g_replayPlaybackActiveAtomic.load(std::memory_order_acquire),
		        channel,
		        g_replayPlaybackPortsMaskAtomic.load(std::memory_order_acquire),
		        g_replayPlaybackGcMaskAtomic.load(std::memory_order_acquire),
		        /*wantGc=*/false))
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (g_replayPlaybackActive && (g_replayPlaybackPortsMask & (1u << channel)) &&
			    !(g_replayPlaybackGcMask & (1u << channel)) && g_simFrame < g_replayPlaybackFrames.size())
			{
				out = g_replayPlaybackFrames[g_simFrame].inputs[channel];
				return true;
			}
		}
		if (ShouldServeReplayPlaybackInput(
		        g_net.IsConnected(),
		        g_sessionRunning.load(std::memory_order_acquire),
		        g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire),
		        channel,
		        g_spectatePlaybackPortsMaskAtomic.load(std::memory_order_acquire),
		        g_spectatePlaybackGcMaskAtomic.load(std::memory_order_acquire),
		        /*wantGc=*/false))
		{
			const auto fn = g_spectateTryGetPadInputAtomic.load(std::memory_order_acquire);
			if (fn && fn(channel, out))
				return true;
		}
		if (!g_net.IsConnected() && channel >= 0 && channel < kMaxNetPlayers && RollbackHarness::IsRunning())
		{
			if (RollbackHarness::TryGetInjectedPad(channel, g_bootSwapCountAtomic.load(std::memory_order_relaxed), out))
				return true;
		}
		if (!g_sessionRunning.load(std::memory_order_relaxed) || channel != 0)
			return false;
		if (g_test.phase == TestPhase::RunA || g_test.phase == TestPhase::RunBVerify)
		{
			// Deterministic input sequence A during 8-frame bit-exact test
			const uint64_t rel = g_simFrame - g_test.baseSimFrame;
			out = PadInput{};
			if (rel >= 1 && rel <= 4)
			{
				out.lx = 1.0f;
				out.buttons = 0x8000u; // A
			}
			return true;
		}
		if (g_test.phase == TestPhase::RunCDiverge || g_test.divergeInput)
		{
			// Distinct input sequence B (jump + special left)
			const uint64_t rel = g_simFrame - g_test.baseSimFrame;
			out = PadInput{};
			if (rel >= 1 && rel <= 5)
			{
				out.lx = -1.0f;
				out.ly = 0.9f;
				out.buttons = 0x4000u | 0x2000u; // B + X
			}
			return true;
		}
		if (g_test.phase == TestPhase::StressLoop || g_test.phase == TestPhase::FuzzLoop)
		{
			static const bool fuzzVpad = [] {
				const char* v = std::getenv("CEMU_ROLLBACK_FUZZ_VPAD");
				return v && v[0] && v[0] != '0';
			}();
			if (fuzzVpad)
			{
				// Deterministic g_simFrame-indexed fighting inputs (movement, attacks, jump, block, burst).
				out = PadInput{};
				const uint64_t f = g_simFrame;
				const uint64_t cycle = f % 90;
				const uint64_t macro = (f / 90) % 4;
				const bool goRight = (macro == 0 || macro == 2);
				const uint32_t dirBtn = goRight ? 0x0400u : 0x0800u; // RIGHT / LEFT
				out.lx = goRight ? 0.9f : -0.9f;
				if (cycle < 18)
				{
					out.buttons = dirBtn | ((cycle % 6 < 3) ? 0x1000u : 0u); // walk + Y
				}
				else if (cycle < 34)
				{
					out.buttons = dirBtn | ((cycle < 22) ? 0x2000u : 0x8000u); // X -> A special
				}
				else if (cycle < 46)
				{
					out.buttons = (cycle < 40) ? 0x4000u : 0x2000u; // B jump -> X aerial
					out.ly = 0.8f;
				}
				else if (cycle < 60)
				{
					out.buttons = 0x0010u; // R block
					out.lx = 0.0f;
				}
				else if (cycle < 74)
				{
					out.buttons = (macro == 3 && cycle < 66) ? 0x0030u : ((cycle % 8 < 4) ? 0xA000u : 0x5000u); // L+R burst / X+A counter / Y+B grab
				}
				else
				{
					out.buttons = (cycle < 80) ? 0x0020u : (dirBtn | 0x8000u); // L support -> A
				}
				return true;
			}
		}
		return false;
	}

	bool TryGetRollbackGCInput(int32_t port, GameCube::PadStatus& out)
	{
		if (g_net.IsConnected() && g_hasActiveNetOp && port >= 0 && port < kMaxNetPlayers &&
		    g_net.IsSlotGC(port) && (g_activeNetOp.activeSlotMask & (1u << port)))
		{
			out = g_activeNetOp.gcInputs[port];
			return true;
		}
		if (ShouldServeReplayPlaybackInput(
		        g_net.IsConnected(),
		        g_sessionRunning.load(std::memory_order_acquire),
		        g_replayPlaybackActiveAtomic.load(std::memory_order_acquire),
		        port,
		        g_replayPlaybackPortsMaskAtomic.load(std::memory_order_acquire),
		        g_replayPlaybackGcMaskAtomic.load(std::memory_order_acquire),
		        /*wantGc=*/true))
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (g_replayPlaybackActive && (g_replayPlaybackPortsMask & (1u << port)) &&
			    (g_replayPlaybackGcMask & (1u << port)) && g_simFrame < g_replayPlaybackFrames.size())
			{
				out = g_replayPlaybackFrames[g_simFrame].gcInputs[port];
				return true;
			}
		}
		if (ShouldServeReplayPlaybackInput(
		        g_net.IsConnected(),
		        g_sessionRunning.load(std::memory_order_acquire),
		        g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire),
		        port,
		        g_spectatePlaybackPortsMaskAtomic.load(std::memory_order_acquire),
		        g_spectatePlaybackGcMaskAtomic.load(std::memory_order_acquire),
		        /*wantGc=*/true))
		{
			const auto fn = g_spectateTryGetGcInputAtomic.load(std::memory_order_acquire);
			if (fn && fn(port, out))
				return true;
		}
		if (!g_net.IsConnected() && port >= 0 && port < kMaxNetPlayers && RollbackHarness::IsRunning())
		{
			if (RollbackHarness::TryGetInjectedGCPad(port, g_bootSwapCountAtomic.load(std::memory_order_relaxed), out))
				return true;
		}
		if (!g_net.IsConnected() && g_sessionRunning.load(std::memory_order_relaxed) && (port == 0 || port == 1))
		{
			// Deterministic native GameCube inputs for CEMU_ROLLBACK_TEST=1 (indexed purely by simFrame!)
			out = GameCube::PadStatus::Neutral();
			const uint64_t rel = g_simFrame - g_test.baseSimFrame;
			if (g_test.phase == TestPhase::RunA || g_test.phase == TestPhase::RunBVerify)
			{
				if (port == 0 && rel >= 1 && rel <= 5)
				{
					out.stickX = 40;
					out.buttons = GameCube::BTN_A;
				}
				else if (port == 1 && rel >= 2 && rel <= 6)
				{
					out.stickX = 215;
					out.buttons = GameCube::BTN_B;
				}
				return true;
			}
			if (g_test.phase == TestPhase::RunCDiverge || g_test.divergeInput)
			{
				if (port == 0 && rel >= 1 && rel <= 5)
				{
					out.stickX = 220;
					out.stickY = 210;
					out.buttons = GameCube::BTN_B | GameCube::BTN_X;
				}
				else if (port == 1 && rel >= 1 && rel <= 5)
				{
					out.stickX = 40;
					out.buttons = GameCube::BTN_X | GameCube::BTN_A;
				}
				return true;
			}
			if (g_test.phase == TestPhase::StressLoop || g_test.phase == TestPhase::FuzzLoop)
			{
				const uint64_t phase = g_simFrame % 40;
				if (port == 0)
				{
					if (phase < 15) { out.stickX = 40; }
					else if (phase < 23) { out.stickX = 60; out.stickY = 210; out.buttons = GameCube::BTN_X; }
					else if (phase < 31) { out.stickX = 210; out.buttons = GameCube::BTN_B; }
				}
				else
				{
					if (phase >= 5 && phase < 20) { out.stickX = 215; }
					else if (phase >= 20 && phase < 29) { out.stickX = 200; out.buttons = GameCube::BTN_A; }
				}
				return true;
			}
		}
		return false;
	}

	void HandleBoundary(int32_t& coreIndex)
	{
		const uint64_t boundaryEnterNs = g_matchPerfArmed.load(std::memory_order_relaxed) ? NowNs() : 0ull;

		struct FrameStartResetGuard
		{
			~FrameStartResetGuard()
			{
				const uint64_t vc = g_virtualCycles.load(std::memory_order_relaxed);
				g_resimFrameStartCycle = vc;
				g_resimAxFallbackLoggedThisFrame = false;
				if (!g_resimulating.load(std::memory_order_relaxed))
					g_lastAllowedAxCycle = vc;
				if (g_matchPerfArmed.load(std::memory_order_relaxed) &&
				    !g_matchPerfSpeculativePaused.load(std::memory_order_relaxed) &&
				    g_sessionRunning.load(std::memory_order_relaxed) &&
				    g_net.IsConnected() && g_hasActiveNetOp)
				{
					g_matchPerf.MarkGuestFrameStart(NowNs());
				}
			}
		} frameStartResetGuard;

		g_pendingBoundary.store(false, std::memory_order_relaxed);
		InitConfigOnce();
		g_bootSwapCount++;
		g_bootSwapCountAtomic.store(g_bootSwapCount, std::memory_order_release);
		g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
		{
			std::lock_guard lk(g_boundaryCvMtx);
			g_boundaryCv.notify_all();
		}

		// Honor BrawlOnline room quit request (e.g. launcher clicked Leave / kicked / join refused)
		if (BrawlOnline::TakeQuitRequest())
		{
			cemuLog_log(LogType::Force, "[4Glory] Quit requested by room state; exiting cleanly");
			ShutdownAll();
			std::_Exit(0);
		}

		// Honor harness pause / frame_advance cleanly at frame boundary
		{
			std::unique_lock lk(g_boundaryCvMtx);
			if (g_harnessPaused && !g_boundaryShuttingDown.load(std::memory_order_acquire))
			{
				g_boundaryCv.wait(lk, [&] {
					return g_boundaryShuttingDown.load(std::memory_order_acquire) || !g_harnessPaused || g_harnessStepFrames > 0;
				});
				if (!g_boundaryShuttingDown.load(std::memory_order_acquire) && g_harnessPaused && g_harnessStepFrames > 0)
					g_harnessStepFrames--;
			}
		}

		// Honor Smash4Online Gameplay-Only Rollback transitions cleanly off all guest fiber stacks
		const bool wasSessionRunning = g_sessionRunning.load(std::memory_order_relaxed);
		OnlinePlugin::OnFrameBoundary(coreIndex);
		if (!wasSessionRunning && g_sessionRunning.load(std::memory_order_relaxed) &&
		    !g_gameplayLocalMatch && !g_net.IsConnected())
		{
			// EngageGameplayMatchRollback() just captured S0 (simFrame=0) for deterministic
			// test/fuzz runs; return immediately so RunA executes 1 real frame before simFrame=1.
			return;
		}

		if (!g_sessionRunning.load(std::memory_order_relaxed))
		{
			if (g_net.IsConfigured() && !OnlinePlugin::IsGameplayRollbackEnabled())
			{
				if (!g_net.ShouldAutoStartAtBoundary(g_bootSwapCount))
					return;
				// Freeze GPU & precompile, arm 4KiB hot-shadow CoW, and run BrawlOnline/GekkoNet handshake!
				TCL::Rollback_WaitGpuIdle();
				coreinit::IPC_QuiesceForSnapshot(std::chrono::milliseconds(2000), /*advanceEpoch=*/false);
				if (PoyoBridge::IsEnabled())
					PoyoBridge::WaitForPrecompile();
				if (g_cow.Init(memory_base, CollectWritableSpans()) == 0)
					return;
				g_simFrame = 0;
				g_simFrameAtomic.store(0, std::memory_order_release);
				ClearHistory();
				RollbackGameOpt::OnRollbackArmed();
				if (PoyoBridge::IsEnabled())
					PoyoBridge::InstallResimSkipHooks();
				const uint64_t ramHash0 = g_cow.GetRamXorHash();
				const uint64_t thrHash0 = coreinit::Rollback_HashThreads();
				EnsureMappedSamplerWired();
				ResetNonGcPadMonotonicHistory();
				SetCurrentFrameDueNs(0LL);
				ResetDelayedLocalMappedVpadHold();
				if (!g_net.StartSession(ramHash0, thrHash0))
					return;
				g_sessionRunning.store(true, std::memory_order_release);
				if (coreinit::__CemuIsParallelCore2())
					coreinit::Rollback_RebuildCoreRunQueueCounts();

				// Drive the very first GekkoNet step (Save(0) + Advance(0)) before leaving HandleBoundary!
				auto onSave = [&](int32_t frame, uint32_t* checksumOut) {
					const uint64_t fKey = static_cast<uint64_t>(static_cast<int64_t>(frame));
					g_simFrame = fKey;
					if (g_history.empty() || g_history.back().simFrame != fKey)
					{
						FrameSnapshot snap = TakeSnapshotSlot();
						CaptureSnapshot(snap, coreIndex, !g_history.empty());
						g_history.push_back(std::move(snap));
						TrimHistory();
					}
					if (checksumOut)
						*checksumOut = FoldHash64(g_cow.GetRamXorHash() ^ coreinit::Rollback_HashThreads());
				};
				auto onLoad = [&](int32_t frame) -> bool {
					return RestoreToFrame(static_cast<uint64_t>(static_cast<int64_t>(frame)), coreIndex, true);
				};
				PadInput in0 = SampleLocalNetInput(0, 0.0);
				if (g_net.StepSession(in0, onSave, onLoad, g_netOps))
				{
					g_netOpCursor = 0;
					g_activeNetOp = g_netOps[0];
					g_hasActiveNetOp = true;
					g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
					g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
					const bool isResim = g_activeNetOp.rollingBack || (g_netOps.size() > 1);
					uint32_t resimOps = 0u;
					for (size_t i = 0; i < g_netOps.size(); ++i)
					{
						if (g_netOps[i].rollingBack || (i + 1 < g_netOps.size()))
							++resimOps;
					}
					g_activeNetRollbackDepth = isResim ? resimOps : 0u;
					g_resimulating.store(isResim, std::memory_order_relaxed);
				}
				return;
			}
			if (g_test.phase == TestPhase::WaitingStart && !OnlinePlugin::IsGameplayRollbackEnabled() && g_bootSwapCount >= g_test.startBootFrame)
			{
				// Freeze virtual clock and disable async host/timed VSync BEFORE waiting for GPU
				// and BEFORE copying resident RAM into the mirror (otherwise LatteThread mutates
				// flipExecuteCountBE / event queues mid-copy!).
				const uint64_t nowCycles = PPCTimer_getFromRDTSC();
				g_virtualCycles.store(nowCycles, std::memory_order_relaxed);
				g_nextVsyncCycle = nowCycles + kVsyncPeriodCycles;
				g_nextAxCycle = nowCycles + kAxPeriodCycles;
				g_active.store(true, std::memory_order_seq_cst);

				TCL::Rollback_WaitGpuIdle();
				coreinit::IPC_QuiesceForSnapshot(std::chrono::milliseconds(2000), /*advanceEpoch=*/false);
				coreinit::SetSingleThreadSchedulerBypass(!coreinit::__CemuIsMulticoreMode());
				if (PoyoBridge::IsEnabled())
					PoyoBridge::WaitForPrecompile();
				if (g_cow.Init(memory_base, CollectWritableSpans()) == 0)
				{
					coreinit::SetSingleThreadSchedulerBypass(false);
					PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
					g_active.store(false, std::memory_order_seq_cst);
					g_test.phase = TestPhase::Done;
					return;
				}
				g_sessionRunning.store(true, std::memory_order_release);
				if (coreinit::__CemuIsParallelCore2())
					coreinit::Rollback_RebuildCoreRunQueueCounts();
				g_simFrame = 0;
				ClearHistory();

				// Capture baseline snapshot S0 (before any delta).
				FrameSnapshot s0 = TakeSnapshotSlot();
				CaptureSnapshot(s0, coreIndex, false);
				g_history.push_back(std::move(s0));

				RollbackGameOpt::OnRollbackArmed();
				if (PoyoBridge::IsEnabled())
					PoyoBridge::InstallResimSkipHooks();

				g_test.baseSimFrame = 0;
				g_test.phase = g_fuzz.enabled ? TestPhase::FuzzLoop : TestPhase::RunA;
				g_test.compiledAtStressStart = PoyoBridge::GetCompiledCount();
				cemuLog_log(LogType::Force, "[RollbackTest] Activated deterministic rollback at bootFrame={}, mode={}, captured S0 (threadsBlob={} B, vcyc={}, flipReq={}, flipReqBE={}, flipExecBE={})",
					g_bootSwapCount, g_fuzz.enabled ? (g_fuzz.noRollback ? "FUZZ_REF" : "FUZZ") : "TEST",
					coreinit::Rollback_GetThreadsSnapshotBytes(g_history.back().threadsSnap), g_virtualCycles.load(std::memory_order_relaxed),
					LatteGPUState.flipRequestCount.load(),
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE) : 0u,
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE) : 0u);
			}
			// Between RestoreBaseSnapshot() and EngageGameplayMatchRollback(), g_active is true
			// (deterministic virtual clock during stage load) while g_sessionRunning is still false.
			// Because TCLSubmitRetireMarker retires guest GPU timestamps immediately on the CPU
			// whenever Rollback::IsActive() is true, skipping host GPU sync here lets NU::CommandManager
			// lap Latte_ThreadEntry during heavy stage loads (e.g. Skyloft) and overwrite live GX2
			// display lists mid-parse, causing GPU command buffer errors or LatteIndices_decode crashes.
			if (g_active.load(std::memory_order_relaxed))
			{
				TCL::Rollback_WaitGpuIdle(false);
				g_prevRenderedHostMarker = TCL::Rollback_GetHostSubmittedMarker();
			}
			return;
		}

		// Active rollback session: 1-frame pipelined GPU sync on rendered frames (wait only for previous
		// rendered frame unless a GPU->guest-RAM write occurred; RestoreToFrame drains fully before rewind).
		const bool prevFrameWasResim = g_resimulating.load(std::memory_order_relaxed);
		if (!prevFrameWasResim)
		{
			const uint64_t tg0 = NowNs();
			if (TCL::Rollback_ConsumeFrameHasGpuGuestWrite())
				TCL::Rollback_WaitGpuIdle();
			else if (g_prevRenderedHostMarker != 0)
				TCL::Rollback_WaitGpuMarker(g_prevRenderedHostMarker);
			g_prevRenderedHostMarker = TCL::Rollback_GetHostSubmittedMarker();
			g_test.lastGpuWaitMs = static_cast<double>(NowNs() - tg0) / 1e6;
		}
		else
		{
			g_test.lastGpuWaitMs = 0.0;
		}

		// ---- BrawlOnline / GekkoNet networked rollback loop ----
		if (g_gameplayLocalMatch)
		{
			if (!g_replayPlaybackActiveAtomic.load(std::memory_order_acquire))
			{
				const bool isSpectate = g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire);
				if (g_gameplayLocalJustEngaged)
				{
					g_gameplayLocalJustEngaged = false;
					if (isSpectate)
					{
						g_spectateLastPacedNs.store(0, std::memory_order_release);
						g_resimulating.store(false, std::memory_order_release);
					}
					return;
				}
				g_simFrame++;
				g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
				if (isSpectate)
				{
					// Live spectate never rolls back: skip per-frame CoW snapshots and pace
					// cleanly to 59.94 fps (honoring Smash4Spectate 0.98x/1.00x/1.02x nudges)
					// or run unthrottled fast-forward catch-up with resim leaf/GPU skips.
					const float targetSpeed = g_spectateTargetSpeedAtomic.load(std::memory_order_acquire);
					const bool fastForward = g_spectateFastForwardAtomic.load(std::memory_order_acquire);
					const bool skipPresent = g_spectateSkipPresentAtomic.load(std::memory_order_acquire);
					const bool resetPacer = g_spectateResetPacerAtomic.exchange(false, std::memory_order_acq_rel);
					const uint64_t prevPacedNs = g_spectateLastPacedNs.load(std::memory_order_acquire);
					const uint64_t nowNs = NowNs();
					const SpectateFramePaceStep pace = ComputeSpectateFramePaceStep(
						prevPacedNs, nowNs, targetSpeed, fastForward, skipPresent, resetPacer);
					g_spectateLastPacedNs.store(pace.nextLastPacedNs, std::memory_order_release);
					if (pace.paceSleepUntilNs > 0 && !g_boundaryShuttingDown.load(std::memory_order_acquire))
					{
						const uint64_t targetUs = pace.paceSleepUntilNs / 1000ULL;
						(void)g_spectatePacingTimer.WaitUntilSteadyUs(
							targetUs,
							HighResPacingTimer::kDefaultPacingSpinTailUs,
							&g_boundaryShuttingDown);
					}
					if (ShouldDrainGpuBeforeEnteringResim(prevFrameWasResim, pace.nextResimulating, g_prevRenderedHostMarker))
					{
						TCL::Rollback_WaitGpuIdle(false);
						g_prevRenderedHostMarker = 0;
					}
					g_resimulating.store(pace.nextResimulating, std::memory_order_release);
					return;
				}
				if (g_cow.IsArmed())
				{
					FrameSnapshot snap = TakeSnapshotSlot();
					CaptureSnapshot(snap, coreIndex, true);
					g_history.push_back(std::move(snap));
					TrimHistory();
					if (!OnlinePlugin::IsGameplayRollbackEnabled())
						g_lastMatchRamHashAtomic.store(g_cow.GetRamXorHash(), std::memory_order_release);
				}
				return;
			}

			// Helper: execute keyframe restore to `restoreFrame` safely off GPU & IOSU IPC.
			auto restoreReplayKeyframe = [&](int32_t restoreFrame) -> bool {
				try
				{
					TCL::Rollback_WaitGpuIdle(true);
					(void)LatteAsyncCommands_waitCommandProcessorIdleSync(500u);
					g_prevRenderedHostMarker = 0;
					ResetLiveFrameGpuSwapTracking();
					const auto ipcQuiesce = coreinit::IPC_QuiesceForSnapshot(std::chrono::milliseconds(500), /*advanceEpoch=*/true);
					if (!ipcQuiesce.quiesced)
					{
						cemuLog_log(LogType::Force,
							"[Smash4Replay] Keyframe restore {} IPC quiesce timed out after {:.2f} ms (inFlight={}, deliveries={}, epoch={})",
							restoreFrame, ipcQuiesce.waitedMs, ipcQuiesce.remainingInFlight,
							ipcQuiesce.remainingDeliveries, ipcQuiesce.newEpoch);
					}
					OnlinePlugin::OnBeforeRollbackRestore(restoreFrame);
					FrameSnapshot restoredHle{};
					if (!g_replayKeyframes.Restore(restoreFrame, memory_base, restoredHle))
						return false;
					g_simFrame = restoredHle.simFrame;
					g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
					coreIndex = restoredHle.coreIndex;
					g_virtualCycles.store(restoredHle.virtualCycles, std::memory_order_relaxed);
					g_nextVsyncCycle = restoredHle.nextVsyncCycle;
					g_nextAxCycle = restoredHle.nextAxCycle;
					g_lastAllowedAxCycle = restoredHle.virtualCycles;
					ppcMainThreadDECCycleStart = restoredHle.decStart;
					ppcMainThreadDECCycleValue = restoredHle.decValue;
					ppcCyclesSince2000TimerClock = restoredHle.cyclesSince2000Timer;
					RestoreHleBlobsHostState(restoredHle, /*preserveAudio=*/false, {}, {});
					coreinit::Rollback_RebuildCoreRunQueueCounts();
					NotifyHostAudioDiscontinuity(1u);
					return true;
				}
				catch (const std::exception& e)
				{
					cemuLog_log(LogType::Force, "[Smash4Replay] Keyframe restore {} failed cleanly: {}", restoreFrame, e.what());
					return false;
				}
				catch (...)
				{
					cemuLog_log(LogType::Force, "[Smash4Replay] Keyframe restore {} failed cleanly (unknown exception)", restoreFrame);
					return false;
				}
			};

			// If a cross-file replay switch or sequential RenderQueue job armed g_pendingLaunch
			// while still inside the prior MeleeScene, break out immediately so Smash4Session::OnFrame
			// restores BaseSnapshot and enters the next replay cleanly at g_simFrame = 0.
			if (g_replayPendingMatchSwitchAtomic.load(std::memory_order_acquire))
			{
				g_resimulating.store(false, std::memory_order_release);
				return;
			}

			// First boundary right after EngageGameplayMatchRollback: frame 0 has NOT simulated yet.
			const bool justEngaged = g_gameplayLocalJustEngaged;
			g_gameplayLocalJustEngaged = false;

			if (!justEngaged)
			{
				// 1. Verify S4SD periodic sync digest and optional per-frame checksum on just-completed frame.
				const int32_t doneFrame = static_cast<int32_t>(g_simFrame);
				bool hasCheck = false;
				uint32_t expectedChk = 0u;
				bool isDigestCheck = false;
				{
					std::lock_guard lk(g_replayPlayMtx);
#if defined(ENABLE_4GLORY_PLUGIN)
					smash4_online::ReplaySyncDigestEntry s4sdEntry{};
					if (g_replayCursor.lookup_sync_digest(doneFrame, s4sdEntry) && s4sdEntry.gameplay_crc32 != 0u)
					{
						hasCheck = true;
						expectedChk = s4sdEntry.gameplay_crc32;
						isDigestCheck = true;
					}
#endif
					if (!hasCheck && g_simFrame < g_replayPlaybackFrames.size())
					{
						const auto& rf = g_replayPlaybackFrames[g_simFrame];
						if (rf.checksum != 0u)
						{
							hasCheck = true;
							expectedChk = rf.checksum;
						}
					}
				}
				if (hasCheck && OnlinePlugin::IsGameplayRollbackEnabled())
				{
					const uint32_t actualChk = OnlinePlugin::ComputeGameplayChecksum(doneFrame);
					if (actualChk != expectedChk)
					{
						std::lock_guard lk(g_replayPlayMtx);
						++g_replayPlaybackMismatches;
						cemuLog_log(LogType::Force,
							"[Smash4Replay] {} MISMATCH at frame={} actual=0x{:08x} expected=0x{:08x} (driftCount={})",
							isDigestCheck ? "S4SD DIGEST" : "CHECKSUM",
							doneFrame, actualChk, expectedChk, g_replayPlaybackMismatches);
					}
				}

				// Advance to next simulation frame.
				g_simFrame++;
				g_simFrameAtomic.store(g_simFrame, std::memory_order_release);

				// 2. Capture periodic in-memory keyframe every 300 frames (5s) for fast scrubbing & -1f step.
				// Avoid spamming uncompressed captures during high-speed seeks when worker backpressure is active.
				const int32_t curFrameNow = static_cast<int32_t>(g_simFrame);
				bool seekInFlight = false;
				{
					std::lock_guard lk(g_replayPlayMtx);
#if defined(ENABLE_4GLORY_PLUGIN)
					g_replayCursor.sync_current_frame(curFrameNow);
#endif
					seekInFlight = g_replaySeeking;
				}
				if (curFrameNow > 0 &&
				    (curFrameNow % ReplayKeyframeRing::kIntervalFrames) == 0 &&
				    !g_replayKeyframes.Has(curFrameNow) &&
				    (!seekInFlight || !g_replayKeyframes.IsOverBackpressureBudget()))
				{
					try
					{
						FrameSnapshot kfHle = TakeSnapshotSlot();
						FillSnapshotTiming(kfHle, coreIndex);
						if (g_replayKeyframes.CaptureWithRamGuard(curFrameNow, memory_base, std::move(kfHle),
						    [&](FrameSnapshot& hle, const std::function<void()>& scanRam) {
							    ExecuteDeadlockFreeSnapshotCapture(
								    [&]() { CaptureFsaHleBlob(hle); },
								    [&]() {
									    coreinit::IPC_ScopedRamSnapshotBarrier ipcRamBarrier(std::chrono::milliseconds(50));
									    CaptureNonFsaHleBlobs(hle);
									    scanRam();
								    });
						    }))
						{
#if defined(ENABLE_4GLORY_PLUGIN)
							std::lock_guard lk(g_replayPlayMtx);
							g_replayCursor.record_keyframe(curFrameNow);
#endif
						}
					}
					catch (const std::exception& e)
					{
						cemuLog_log(LogType::Force, "[Smash4Replay] Periodic keyframe {} capture degraded cleanly: {}", curFrameNow, e.what());
					}
					catch (...)
					{
						cemuLog_log(LogType::Force, "[Smash4Replay] Periodic keyframe {} capture degraded cleanly (unknown exception)", curFrameNow);
					}
				}
			}

			// 3. Process seek arrival, end-of-replay, control commands, and pause/speed pacing loop.
			while (true)
			{
				bool breakForMatchSwitch = false;
				bool doReturnToCss = false;
				bool doCleanExit = false;
				bool needRestore = false;
				int32_t restoreTargetKf = 0;
				bool shouldWaitPaused = false;
				bool shouldMuteAudio = false;
				bool nextResim = false;
				bool isRenderModeNow = false;
				bool seekingNow = false;
				bool doRenderBeginSegment = false;
				uint64_t renderBeginTick = 0;
				bool doRenderEndSegment = false;
				uint64_t renderEndTick = 0;
				bool doPushRenderVideoTick = false;
				uint64_t renderVideoTick = 0;
				uint64_t paceSleepUntilNs = 0;
				uint32_t playTotalLog = 0;
				uint32_t playMismatchesLog = 0;
				bool logCompleteNow = false;

				{
					std::lock_guard lk(g_replayPlayMtx);
					if (!g_replayPlaybackActive || g_boundaryShuttingDown.load(std::memory_order_acquire))
						break;

					const uint32_t totalFrames = static_cast<uint32_t>(g_replayPlaybackFrames.size());
					const uint32_t effectiveEnd = (g_replayPlaybackOpts.endFrame > 0 &&
					                               static_cast<uint32_t>(g_replayPlaybackOpts.endFrame) < totalFrames)
						? static_cast<uint32_t>(g_replayPlaybackOpts.endFrame)
						: totalFrames;
					const int32_t maxValidFrame = (effectiveEnd > 0u) ? static_cast<int32_t>(effectiveEnd - 1u) : 0;

					// Drain all queued playback control commands (Play/Pause, +1f, -1f, Speed, Seek, Exit).
					ReplaySeekState seekState{};
					seekState.paused = g_replayPaused;
					seekState.pausedBeforeSeek = g_replayPausedBeforeSeek;
					seekState.seeking = g_replaySeeking;
					seekState.reachedEnd = g_replayReachedEnd;
					seekState.seekTargetFrame = g_replaySeekTargetFrame;
					seekState.seekFromFrame = g_replaySeekFromFrame;
					seekState.pendingSteps = g_replayPendingSteps;
					ReplaySeekCtrlEffects seekFx{};
					auto nearestKfLookup = [&](int32_t probeFrame) -> int32_t {
						return g_replayKeyframes.NearestAtOrBefore(probeFrame);
					};

					while (!g_replayCtrlQueue.empty())
					{
						const ReplayCtrlCmd cmd = g_replayCtrlQueue.front();
						g_replayCtrlQueue.pop_front();
						const int32_t curF = static_cast<int32_t>(g_simFrame);
						switch (cmd.kind)
						{
						case ReplayCtrlCmdKind::RequestExit:
							g_replayExitRequested = true;
							seekFx.needRestore = false;
							break;
						case ReplayCtrlCmdKind::TogglePause:
							seekFx.restartFromStartFrame = false;
							seekFx.resetPacerNow = false;
							ApplyReplaySeekControl(seekState, seekFx, ReplaySeekCtrlAction::TogglePause,
								0, false, curF, maxValidFrame, nearestKfLookup);
							if (seekFx.restartFromStartFrame)
							{
								ReplayCtrlCmd restart{};
								restart.kind = ReplayCtrlCmdKind::SeekToFrame;
								restart.intArg = std::clamp<int32_t>(g_replayPlaybackOpts.startFrame, 0, maxValidFrame);
								g_replayCtrlQueue.push_front(restart);
							}
							if (seekFx.resetPacerNow)
								g_replayLastPacedNs = NowNs();
							break;
						case ReplayCtrlCmdKind::SetPaused:
							seekFx.resetPacerNow = false;
							ApplyReplaySeekControl(seekState, seekFx, ReplaySeekCtrlAction::SetPaused,
								0, cmd.boolArg, curF, maxValidFrame, nearestKfLookup);
							if (seekFx.resetPacerNow)
								g_replayLastPacedNs = NowNs();
							break;
						case ReplayCtrlCmdKind::StepForward:
							ApplyReplaySeekControl(seekState, seekFx, ReplaySeekCtrlAction::StepForward,
								cmd.intArg, false, curF, maxValidFrame, nearestKfLookup);
							break;
						case ReplayCtrlCmdKind::StepBackward:
							seekFx.syncCursorToBestKf = false;
							ApplyReplaySeekControl(seekState, seekFx, ReplaySeekCtrlAction::StepBackward,
								cmd.intArg, false, curF, maxValidFrame, nearestKfLookup);
#if defined(ENABLE_4GLORY_PLUGIN)
							if (seekFx.syncCursorToBestKf)
								g_replayCursor.sync_current_frame(seekFx.syncedKf);
#endif
							break;
						case ReplayCtrlCmdKind::SetSpeed:
							g_replaySpeed = std::clamp(cmd.floatArg, 0.25f, 4.0f);
#if defined(ENABLE_4GLORY_PLUGIN)
							g_replayCursor.set_speed(g_replaySpeed);
#endif
							g_replayLastPacedNs = NowNs();
							break;
						case ReplayCtrlCmdKind::SetPlaybackStop:
							g_replayPlaybackStopFrame = cmd.intArg;
							break;
						case ReplayCtrlCmdKind::StartRenderSegment:
						{
							const int32_t targetStart = std::clamp<int32_t>(cmd.intArg, 0, maxValidFrame);
							g_replayPlaybackOpts.startFrame = targetStart;
							g_replayPlaybackOpts.endFrame = cmd.intArg2;
							g_replayRenderSegmentOpen = false;
							g_replayRenderSegmentDoneAtomic.store(false, std::memory_order_release);
							ApplyReplaySeekControl(seekState, seekFx, ReplaySeekCtrlAction::StartRenderSegment,
								targetStart, false, curF, maxValidFrame, nearestKfLookup);
							break;
						}
						case ReplayCtrlCmdKind::SeekToFrame:
							ApplyReplaySeekControl(seekState, seekFx, ReplaySeekCtrlAction::SeekToFrame,
								cmd.intArg, false, curF, maxValidFrame, nearestKfLookup);
							break;
						case ReplayCtrlCmdKind::SeekRelative:
							ApplyReplaySeekControl(seekState, seekFx, ReplaySeekCtrlAction::SeekRelative,
								cmd.intArg, false, curF, maxValidFrame, nearestKfLookup);
							break;
						}
					}

					g_replayPaused = seekState.paused;
					g_replayPausedBeforeSeek = seekState.pausedBeforeSeek;
					g_replaySeeking = seekState.seeking;
					g_replayReachedEnd = seekState.reachedEnd;
					g_replaySeekTargetFrame = seekState.seekTargetFrame;
					g_replaySeekFromFrame = seekState.seekFromFrame;
					g_replayPendingSteps = seekState.pendingSteps;
					needRestore = seekFx.needRestore;
					restoreTargetKf = seekFx.restoreTargetKf;
					isRenderModeNow = g_replayPlaybackOpts.renderMode;

					if (g_replayPendingMatchSwitchAtomic.load(std::memory_order_acquire))
					{
						breakForMatchSwitch = true;
					}
					else if (g_replayExitRequested)
					{
						g_replayPlaybackActive = false;
						doCleanExit = g_replayPlaybackOpts.isCliReplay;
						doReturnToCss = !g_replayPlaybackOpts.isCliReplay;
					}
					else if (!needRestore && g_replayPlaybackOpts.renderMode)
					{
						const int32_t curF = static_cast<int32_t>(g_simFrame);
						const int32_t clipStart = std::clamp<int32_t>(g_replayPlaybackOpts.startFrame, 0, maxValidFrame);
						const uint32_t clipEnd = (g_replayPlaybackOpts.endFrame > 0 &&
						                          static_cast<uint32_t>(g_replayPlaybackOpts.endFrame) <= totalFrames)
							? static_cast<uint32_t>(g_replayPlaybackOpts.endFrame)
							: totalFrames;
						const auto renderDec = DecideReplayRenderBoundaryStep(
							/*pendingMatchSwitch=*/false,
							g_replayRenderSegmentDoneAtomic.load(std::memory_order_acquire),
							curF, clipStart, clipEnd);
						switch (renderDec.action)
						{
						case ReplayRenderBoundaryAction::BreakForMatchSwitch:
							breakForMatchSwitch = true;
							break;
						case ReplayRenderBoundaryAction::WaitPausedDone:
							shouldWaitPaused = true;
							shouldMuteAudio = false;
							break;
						case ReplayRenderBoundaryAction::SeekBeforeStart:
							g_replaySeeking = true;
							g_replaySeekTargetFrame = clipStart;
							nextResim = renderDec.nextResimulating;
							shouldMuteAudio = false;
							break;
						case ReplayRenderBoundaryAction::EndSegmentNow:
							g_replaySeeking = false;
							if (g_replayRenderSegmentOpen)
							{
								doRenderEndSegment = true;
								renderEndTick = static_cast<uint64_t>(clipEnd) * kClipRenderFrameTicks;
								g_replayRenderSegmentOpen = false;
							}
							g_replayRenderSegmentDoneAtomic.store(true, std::memory_order_release);
							g_replayReachedEnd = true;
							g_replayPaused = true;
							shouldWaitPaused = true;
							shouldMuteAudio = false;
							break;
						case ReplayRenderBoundaryAction::RecordFrameNow:
							g_replaySeeking = false;
							if (!g_replayRenderSegmentOpen)
							{
								g_replayRenderSegmentOpen = true;
								doRenderBeginSegment = true;
								renderBeginTick = static_cast<uint64_t>(clipStart) * kClipRenderFrameTicks;
							}
							nextResim = false;
							shouldMuteAudio = false;
							doPushRenderVideoTick = true;
							renderVideoTick = static_cast<uint64_t>(curF) * kClipRenderFrameTicks;
							break;
						}
					}
					else if (!needRestore)
					{
						// Authoritative seek/present decision: frame `g_replaySeekTargetFrame` MUST run with
						// nextResim = false (presenting to GPU) BEFORE seeking clears and paused wait parks!
						if (g_replaySeeking)
						{
							const auto stepDec = DecideReplaySeekPresentStep(
								static_cast<int32_t>(g_simFrame),
								g_replaySeekTargetFrame,
								true,
								g_replayPausedBeforeSeek);
							if (!stepDec.stillSeeking)
							{
								g_replaySeeking = false;
								g_replayPaused = stepDec.nextPaused;
								g_replayLastPacedNs = NowNs();
								g_replayLastSeekRepaintNs = 0;
							}
						}

						// Interactive Clip Mode end stop boundary: pause cleanly on clip end.
						if (!g_replaySeeking && !g_replayPaused &&
						    g_replayPlaybackStopFrame > 0 &&
						    static_cast<int32_t>(g_simFrame) >= g_replayPlaybackStopFrame)
						{
							g_replayPaused = true;
							g_replayPendingSteps = 0;
						}

						// Check end-of-replay boundary.
						if (!g_replaySeeking && g_simFrame >= effectiveEnd)
						{
							if (!g_replayReachedEnd)
							{
								logCompleteNow = true;
								playTotalLog = effectiveEnd;
								playMismatchesLog = g_replayPlaybackMismatches;
							}
							if (g_replayPlaybackOpts.exitOnEnd)
							{
								g_replayReachedEnd = true;
								g_replayExitRequested = true;
								g_replayPlaybackActive = false;
								doCleanExit = true;
							}
							else if (!g_replayPlaybackOpts.isCliReplay)
							{
								g_replayPlaybackActive = false;
								doReturnToCss = true;
							}
							else
							{
								g_replayReachedEnd = true;
								g_replayPaused = true;
								g_replayPendingSteps = 0;
							}
						}

						if (g_replayPlaybackActive)
						{
							if (g_replaySeeking)
							{
								const auto stepDec = DecideReplaySeekPresentStep(
									static_cast<int32_t>(g_simFrame),
									g_replaySeekTargetFrame,
									true,
									g_replayPausedBeforeSeek);
								nextResim = stepDec.nextResimulating;
								shouldMuteAudio = true;
								seekingNow = true;
							}
							else if (g_replayPaused)
							{
								if (g_replayPendingSteps > 0)
								{
									--g_replayPendingSteps;
									nextResim = false;
									shouldMuteAudio = true;
								}
								else
								{
									shouldWaitPaused = true;
									shouldMuteAudio = true;
								}
							}
							else
							{
								const bool speedIsNormal = (std::fabs(g_replaySpeed - 1.0f) <= 0.05f);
								shouldMuteAudio = !speedIsNormal;
								if (g_replaySpeed > 1.05f)
								{
									const uint32_t stride = (g_replaySpeed >= 3.5f) ? 4u : 2u;
									nextResim = ((g_simFrame % stride) != 0u);
								}
								else
								{
									nextResim = false;
								}
								const double framePeriodNs = (1e9 / 59.94005994) / static_cast<double>(g_replaySpeed);
								const uint64_t nowNs = NowNs();
								if (g_replayLastPacedNs == 0 || nowNs > g_replayLastPacedNs + 250000000ULL)
									g_replayLastPacedNs = nowNs;
								else
									g_replayLastPacedNs += static_cast<uint64_t>(framePeriodNs);
								if (g_replayLastPacedNs > nowNs)
									paceSleepUntilNs = g_replayLastPacedNs;
							}
						}
					}
				} // unlock g_replayPlayMtx

				if (breakForMatchSwitch)
				{
					g_resimulating.store(false, std::memory_order_release);
					return;
				}

				if (logCompleteNow)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Replay] Playback COMPLETE (frames={}, mismatches={})",
						playTotalLog, playMismatchesLog);
				}

#if defined(ENABLE_4GLORY_PLUGIN)
				if (doRenderBeginSegment)
				{
					// Drain warmup GPU frames WITHOUT aborting draws, then flush any stale readback
					// slots before opening the clip segment so frame 0 is crisp and pre-segment frames are excluded.
					TCL::Rollback_WaitGpuIdle(false);
					(void)LatteAsyncCommands_flushClipReadbackSync(2000u);
					{
						std::lock_guard tlk(g_replayRenderTickMtx);
						g_replayRenderVideoTickQueue.clear();
					}
					g_replayRenderAudioTickAtomic.store(renderBeginTick, std::memory_order_release);
					smash4_online::global_clip_recorder().begin_segment(renderBeginTick, kClipRenderTicksPerSecond);
				}
				if (doRenderEndSegment)
				{
					auto& rec = smash4_online::global_clip_recorder();
					rec.mark_segment_end(renderEndTick);
					// Drain submitted Latte draws WITHOUT aborting pending frames, then synchronously
					// flush VulkanClipReadbackRing on LatteThread so the final 1-3 in-flight frames
					// reach ClipRecorder before end_segment() closes the segment.
					TCL::Rollback_WaitGpuIdle(false);
					(void)LatteAsyncCommands_flushClipReadbackSync(2000u);
					(void)rec.end_segment();
				}
				if (doPushRenderVideoTick)
				{
					// Prevent CPU simulation from outrunning Vulkan readback by >4 frames during uncapped render.
					for (int waitIter = 0; waitIter < 400; ++waitIter)
					{
						size_t qSize = 0;
						{
							std::lock_guard tlk(g_replayRenderTickMtx);
							qSize = g_replayRenderVideoTickQueue.size();
						}
						if (qSize < 4u || g_boundaryShuttingDown.load(std::memory_order_acquire))
							break;
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					}
					g_replayRenderAudioTickAtomic.store(renderVideoTick, std::memory_order_release);
					std::lock_guard tlk(g_replayRenderTickMtx);
					g_replayRenderVideoTickQueue.push_back(renderVideoTick);
				}
#endif

				if (needRestore)
				{
					bool isRenderRestore = false;
					{
						std::lock_guard lk(g_replayPlayMtx);
						isRenderRestore = g_replayPlaybackOpts.renderMode;
					}
					if (!isRenderRestore)
						SetReplayHostAudioMuted(true);
					bool restoredOk = false;
					int32_t tryKf = restoreTargetKf;
					while (tryKf >= 0)
					{
						if (restoreReplayKeyframe(tryKf))
						{
							restoredOk = true;
							break;
						}
						tryKf = ResolveReplayKeyframeRestoreFallback(tryKf, [&](int32_t probeFrame) -> int32_t {
							return g_replayKeyframes.Count() > 0u
								? g_replayKeyframes.NearestAtOrBefore(probeFrame)
								: -1;
						});
					}
					if (restoredOk)
					{
						if (isRenderRestore)
						{
							std::lock_guard lk(g_replayPlayMtx);
#if defined(ENABLE_4GLORY_PLUGIN)
							g_replayCursor.sync_current_frame(static_cast<int32_t>(g_simFrame));
#endif
							continue;
						}
						ReplaySeekPresentDecision postRestore{};
						{
							std::lock_guard lk(g_replayPlayMtx);
#if defined(ENABLE_4GLORY_PLUGIN)
							g_replayCursor.sync_current_frame(static_cast<int32_t>(g_simFrame));
#endif
							postRestore = DecideReplaySeekPresentStep(
								static_cast<int32_t>(g_simFrame),
								g_replaySeekTargetFrame,
								g_replaySeeking,
								g_replayPausedBeforeSeek);
							if (!postRestore.stillSeeking)
							{
								g_replaySeeking = false;
								g_replayPaused = postRestore.nextPaused;
								g_replayLastPacedNs = NowNs();
								g_replayLastSeekRepaintNs = 0;
							}
						}
						// When stillSeeking (including exact-keyframe restore where simFrame == targetFrame),
						// immediately return into the guest to simulate/present (nextResimulating=false on targetFrame!).
						g_resimulating.store(postRestore.nextResimulating, std::memory_order_release);
						if (postRestore.stillSeeking)
						{
							const uint64_t nowNs = NowNs();
							if (ShouldRequestReplaySeekOverlayRepaint(
							        isRenderRestore, true, postRestore.nextResimulating,
							        nowNs, g_replayLastSeekRepaintNs))
							{
								g_replayLastSeekRepaintNs = nowNs;
								LatteAsyncCommands_requestOverlayRepaint();
							}
							return;
						}
						LatteAsyncCommands_requestOverlayRepaint();
						continue;
					}
					else
					{
						std::lock_guard lk(g_replayPlayMtx);
						g_replaySeeking = false;
						g_replayLastSeekRepaintNs = 0;
					}
				}

				if (doCleanExit || doReturnToCss)
				{
					auto clearReplayFlags = [&]() noexcept {
						g_replayPlaybackActiveAtomic.store(false, std::memory_order_release);
						g_replayPlaybackPortsMaskAtomic.store(0u, std::memory_order_release);
						g_replayPlaybackGcMaskAtomic.store(0u, std::memory_order_release);
						SetParallelCore2AudioActive(
							coreinit::__CemuIsParallelCore2() &&
							g_sessionRunning.load(std::memory_order_acquire) &&
							!g_spectatePlaybackActiveAtomic.load(std::memory_order_acquire));
					};
					if (coreinit::__CemuIsParallelCore2() && coreinit::OSIsSchedulerActive())
					{
						coreinit::ScopedParallelCore2Pause pauseCore2;
						clearReplayFlags();
						coreinit::Rollback_RebuildCoreRunQueueCounts();
					}
					else
					{
						clearReplayFlags();
					}
					SyncHostAudioOnlineRollbackMode(false);
					ResetReplayHostAudioMute();
					LatteAsyncCommands_requestResetLastTvFrame();
					g_resimulating.store(false, std::memory_order_release);
					if (doReturnToCss)
						OnlinePlugin::RequestReturnToCss();
					return;
				}

				SetReplayHostAudioMuted(shouldMuteAudio);

				if (shouldWaitPaused)
				{
					g_resimulating.store(false, std::memory_order_release);
					if (const auto hostTick = g_replayHostTickCb.load(std::memory_order_acquire))
						hostTick();
					if (g_replayPendingMatchSwitchAtomic.load(std::memory_order_acquire))
						return;
					LatteAsyncCommands_requestOverlayRepaint();
					std::unique_lock lk(g_replayPlayMtx);
					g_replayCtrlCv.wait_for(lk, std::chrono::milliseconds(16), [&] {
						return g_boundaryShuttingDown.load(std::memory_order_acquire) ||
						       !g_replayPlaybackActive ||
						       g_replayPendingMatchSwitchAtomic.load(std::memory_order_acquire) ||
						       !g_replayCtrlQueue.empty();
					});
					continue;
				}

				// Pace slow-mo (0.25x / 0.5x) and normal/fast playback while keeping overlay 60 FPS responsive.
				if (paceSleepUntilNs > 0)
				{
					bool interrupted = false;
					while (!interrupted)
					{
						const uint64_t nowNs = NowNs();
						if (nowNs >= paceSleepUntilNs)
							break;
						const uint64_t remNs = paceSleepUntilNs - nowNs;
						const uint64_t chunkNs = std::min<uint64_t>(remNs, 16000000ULL);
						{
							std::unique_lock lk(g_replayPlayMtx);
							interrupted = g_replayCtrlCv.wait_for(
								lk,
								std::chrono::nanoseconds(chunkNs),
								[&] {
									return g_boundaryShuttingDown.load(std::memory_order_acquire) ||
									       !g_replayPlaybackActive ||
									       g_replayPendingMatchSwitchAtomic.load(std::memory_order_acquire) ||
									       !g_replayCtrlQueue.empty();
								});
						}
						if (!interrupted && remNs > 16000000ULL)
							LatteAsyncCommands_requestOverlayRepaint();
					}
					if (interrupted)
						continue;
				}

				if (ShouldDrainGpuBeforeEnteringResim(prevFrameWasResim, nextResim, g_prevRenderedHostMarker))
				{
					TCL::Rollback_WaitGpuIdle(false);
					g_prevRenderedHostMarker = 0;
				}
				const uint64_t seekRepaintNowNs = NowNs();
				if (ShouldRequestReplaySeekOverlayRepaint(
				        isRenderModeNow, seekingNow, nextResim, seekRepaintNowNs, g_replayLastSeekRepaintNs))
				{
					g_replayLastSeekRepaintNs = seekRepaintNowNs;
					LatteAsyncCommands_requestOverlayRepaint();
				}
				g_resimulating.store(nextResim, std::memory_order_release);
				return;
			}
			return;
		}

		if (g_net.IsConnected())
		{
			const bool perfArmedNow = g_matchPerfArmed.load(std::memory_order_relaxed);
			const bool completedWasResim = g_resimulating.load(std::memory_order_relaxed);
			const uint64_t presentedWallNs = (perfArmedNow && !completedWasResim) ? NowNs() : 0ull;
			uint64_t completedCowSaveNs = 0ull;

			auto saveFrameSlotImpl = [&](int32_t frame, uint32_t* checksumOut, int32_t explicitReplayFrame) {
				const uint64_t fKey = static_cast<uint64_t>(static_cast<int64_t>(frame));
				g_simFrame = fKey;
				if (g_history.empty() || g_history.back().simFrame != fKey)
				{
					const uint64_t tCow0 = (perfArmedNow && explicitReplayFrame >= 0) ? NowNs() : 0ull;
					FrameSnapshot snap = TakeSnapshotSlot();
					CaptureSnapshot(snap, coreIndex, true);
					g_history.push_back(std::move(snap));
					TrimHistory();
					if (tCow0 != 0ull)
						completedCowSaveNs += (NowNs() - tCow0);
				}
				const bool gameplayRollback = OnlinePlugin::IsGameplayRollbackEnabled();
				const uint64_t rh = gameplayRollback ? 0ULL : g_cow.GetRamXorHash();
				if (!gameplayRollback)
					g_lastMatchRamHashAtomic.store(rh, std::memory_order_release);
				// WiiuNet sets saveFrame = op.frame + 1 (post-frame snapshot slot for executed op.frame),
				// whereas legacy GekkoNet uses saveFrame == op.frame. Use the explicit executed op frame
				// so live .sm4rep replay recording and spectate streaming work across both engines.
				const int32_t replayFrame = (explicitReplayFrame >= 0)
					? explicitReplayFrame
					: ((g_hasActiveNetOp && !g_activeNetOp.saveAfter && g_activeNetOp.frame == frame && frame >= 0)
						? g_activeNetOp.frame
						: -1);
				const bool recordReplayFrame = (gameplayRollback && g_hasActiveNetOp && replayFrame >= 0);
				uint32_t computedChk = 0;
				if (checksumOut || recordReplayFrame)
				{
					if (gameplayRollback)
						computedChk = OnlinePlugin::ComputeGameplayChecksum(recordReplayFrame ? replayFrame : frame);
					else if (checksumOut)
					{
						const uint64_t th = coreinit::Rollback_HashThreads();
						computedChk = FoldHash64(rh ^ th);
					}
					if (checksumOut)
						*checksumOut = computedChk;
					g_net.NotifyFrameChecksum(frame, rh, computedChk);
				}
				if (recordReplayFrame)
				{
					const uint64_t uFrame = static_cast<uint64_t>(replayFrame);
					auto& e = g_replayRing[uFrame % g_replayRing.size()];
					e.valid = true;
					e.frame = static_cast<uint32_t>(uFrame);
					e.activeSlotMask = g_activeNetOp.activeSlotMask;
					e.gcSlotMask = OnlinePlugin::GetGcSlotMask();
					for (int s = 0; s < static_cast<int>(kMaxReplaySlots) && s < kMaxNetPlayers; ++s)
					{
						e.inputs[s] = g_activeNetOp.inputs[s];
						e.gcInputs[s] = g_activeNetOp.gcInputs[s];
					}
					e.checksum = computedChk;
					if (!g_replayHaveSaved || uFrame > g_replayMaxSavedFrame)
					{
						g_replayHaveSaved = true;
						g_replayMaxSavedFrame = uFrame;
					}
					while (g_replayMaxSavedFrame >= 16 && g_replayCommittedNext <= g_replayMaxSavedFrame - 16)
					{
						auto& c = g_replayRing[g_replayCommittedNext % g_replayRing.size()];
						if (c.valid && c.frame == static_cast<uint32_t>(g_replayCommittedNext))
						{
							OnlinePlugin::OnConfirmedReplayFrame(c.frame, c.activeSlotMask, c.gcSlotMask, c.inputs, c.gcInputs, c.checksum);
							c.valid = false;
						}
						++g_replayCommittedNext;
					}
				}
			};
			auto saveFrameSlot = [&](int32_t frame, uint32_t* checksumOut) {
				saveFrameSlotImpl(frame, checksumOut, -1);
			};

			// Finish the just-executed frame before advancing cursor or stepping GekkoNet.
			if (g_hasActiveNetOp)
				OnlinePlugin::OnRollbackFrameEnd(g_activeNetOp.frame, g_resimulating.load(std::memory_order_relaxed));

			// Complete any SaveEvent deferred until after the just-finished AdvanceEvent.
			if (g_hasActiveNetOp && g_activeNetOp.saveAfter)
			{
				saveFrameSlotImpl(g_activeNetOp.saveFrame, g_activeNetOp.checksumOut, g_activeNetOp.frame);
			}

			if (perfArmedNow && g_hasActiveNetOp)
			{
				const bool burstContinuing = (g_netOpCursor + 1 < g_netOps.size());
				g_matchPerf.OnNetFrameCompleted(
					boundaryEnterNs, completedCowSaveNs, completedWasResim, burstContinuing, presentedWallNs);
			}

			// Continue executing remaining ops in the current GekkoNet/WiiuNet rollback burst, if any.
			if (g_netOpCursor + 1 < g_netOps.size())
			{
				// Wave 2 (BrawlOnline DeferredReadDueInRerun): if a PacedSleepLead prepaid rollback
				// burst reaches or crosses the frame's scheduled due instant mid-rerun, capture
				// local input immediately at this resim boundary instead of waiting for remaining
				// resim ops to complete (cuts late-read error to <= 1 resim frame and keeps due
				// fresh inside TimedHistory / MappedHistory).
				uint64_t deferredTargetFrame = 0ull;
				if (g_net.ShouldCaptureDeferredLocalInputNow(&deferredTargetFrame))
				{
					const PadInput dueIn = SampleLocalNetInput(deferredTargetFrame, 0.0, /*useScheduledDue=*/true);
					(void)g_net.CaptureDeferredLocalInput(dueIn);
				}

				const bool wasResim = g_resimulating.load(std::memory_order_relaxed);
				g_netOpCursor++;
				g_activeNetOp = g_netOps[g_netOpCursor];
				g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
				g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
				VulkanShaderObs::SetInMatchCombatWindow(VulkanShaderObs::ComputeInMatchCombatWindow(
					true, true, g_simFrame, OnlinePlugin::ShouldForceSyncPipelineCompile(),
					VulkanShaderObs::IsMatchResultEntered() || VulkanShaderObs::IsSpeculativeResultPaused()));
				// Respect g_activeNetOp.rollingBack so stalled or pre-paid resim-only bursts
				// never flip g_resimulating=false on the final resimulated frame.
				const bool stillResim = g_activeNetOp.rollingBack || (g_netOpCursor + 1 < g_netOps.size());
				g_resimulating.store(stillResim, std::memory_order_relaxed);
				if (wasResim && !stillResim)
				{
					g_net.NoteNonPrepaidRollbackLiveStart();
					nsyshid::GameCubeAdapterDevice::SyncHostRumbleFromState();
					const uint32_t depth = g_activeNetRollbackDepth;
					g_activeNetRollbackDepth = 0u;
					if (OnlinePlugin::IsRollbackFreeAudioActive())
						NotifyHostAudioRollbackBurst(depth);
					else
						NotifyHostAudioDiscontinuity(depth);
				}
				if (!stillResim)
				{
					g_activeLiveFrameDueNs = GetCurrentFrameDueNs();
					g_activeLiveCpuThrottleSlackNs = g_net.LastPaceThrottleSlackNs();
					BeginLiveNetPresentedFrame(g_activeLiveFrameDueNs, g_activeLiveCpuThrottleSlackNs);
				}
				OnlinePlugin::OnRollbackFrameBegin(g_activeNetOp.frame, stillResim);
				return;
			}

			// Release rollback-free audio pins and trim history for all confirmed frames.
			const int32_t confirmedFrame = g_net.ConfirmedGekkoFrame();
			if (confirmedFrame >= 0)
				OnlinePlugin::OnRollbackConfirmedFrame(confirmedFrame);

			// Finished the current frame/burst! Check if test session frame target is reached.
			const uint64_t completedFrames = g_net.Stats().framesSimulated;
			if (!g_netFinishedLogged && g_net.SessionFrames() > 0 && completedFrames >= g_net.SessionFrames())
			{
				g_netFinishedLogged = true;
				g_net.LogSummary();
			}
			if (g_netFinishedLogged && g_net.SessionFrames() > 0 && completedFrames >= g_net.SessionFrames() + 20)
			{
				if (const char* ae = std::getenv("CEMU_NET_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
				{
					TCL::Rollback_WaitGpuIdle();
					g_net.LogSummary();
					std::_Exit(0);
				}
			}

			// Pace to 59.94 Hz using EMA drift pacing AND sample subframe input suggestions at ~1000 Hz.
			// When a stalled resim-only burst just completed while already stalled on a missing remote
			// packet, skip pacing sleep and go straight back to StepSession so we do not add a
			// spurious 16.68 ms sleep on top of an active network stall.
			const uint64_t nextLocalIdx = completedFrames;
			const uint64_t curLocalIdx = (completedFrames > 0) ? (completedFrames - 1) : 0;
			const bool endedOnStalledResimOnly =
				g_hasActiveNetOp && g_activeNetOp.rollingBack && (g_net.GetLiveStallMs() > 0u);
			if (!endedOnStalledResimOnly)
			{
				g_net.PaceAndSampleSubframe(nextLocalIdx, [&](double phase) {
					return SampleLocalNetInput(curLocalIdx, phase);
				});
#if defined(ENABLE_4GLORY_PLUGIN)
				SyncHostAudioSlowPaceRate(WiiuNetAdapter::ActiveSlowPaceRate());
#endif
			}
			else
			{
				// Stalled resim-only burst skipped pacing: clear stale pre-stall due timestamp so
				// SampleLocalNetInput() reads live host state instead of rewinding input_at() (#397).
				SetCurrentFrameDueNs(0LL);
			}

			bool didLoad = false;
			auto onLoad = [&](int32_t frame) -> bool {
				didLoad = true;
				const uint64_t tLoad0 = perfArmedNow ? NowNs() : 0ull;
				const bool ok = RestoreToFrame(
					static_cast<uint64_t>(static_cast<int64_t>(frame)),
					coreIndex,
					true,
					ShouldAbortPendingGpuDrawsOnRestore(/*isLiveNetSession=*/true));
				if (ok && tLoad0 != 0ull)
					g_matchPerf.RecordRollbackRestore(NowNs() - tLoad0);
				return ok;
			};

			// W1.3: Flush armed PacedSleepLead pre-paid rollback BEFORE sampling live input so
			// premature reads never advance PadMonotonic or eat short taps (BrawlOnline #399).
			// If no prepaid rollback ran (e.g. pending misprediction resolved before flush),
			// finish waiting the remaining sleep slack (if still before scheduled due) before
			// sampling real live input so we never sample 1-12 ms prematurely (#397).
			// If onLoad failed inside TryFlushPrepaidRollback, HasPeerDisconnected() is already
			// true so we fail closed immediately without sampling or stepping.
			bool stepped = false;
			if (g_net.IsPrepaidRollbackPending())
			{
				stepped = g_net.TryFlushPrepaidRollback(onLoad, g_netOps);
				if (!stepped && !g_net.HasPeerDisconnected() && g_net.HasPendingPrepaidLiveWait())
				{
					g_net.PaceAndSampleSubframe(nextLocalIdx, [&](double phase) {
						return SampleLocalNetInput(curLocalIdx, phase);
					});
				}
			}
			if (!stepped && !g_net.HasPeerDisconnected())
			{
				PadInput localIn{};
				uint64_t deferredDueUs = 0ull;
				int64_t sampledDueNs = 0LL;
				bool harnessOverrideUsed = false;
				if (g_net.TakeDeferredLocalInput(nextLocalIdx, localIn, &deferredDueUs))
				{
					sampledDueNs = (deferredDueUs > 0ull)
						? static_cast<int64_t>(deferredDueUs) * 1000LL
						: GetCurrentFrameDueNs();
				}
				else
				{
					sampledDueNs = GetCurrentFrameDueNs();
					localIn = SampleLocalNetInput(nextLocalIdx, 0.0, /*useScheduledDue=*/true, &harnessOverrideUsed);
				}
				stepped = g_net.StepSession(localIn, saveFrameSlot, onLoad, g_netOps);
				if (auto& sfRt = GetSubframeSelfTestRuntime();
				    sfRt.armed.load(std::memory_order_acquire) &&
				    ShouldAuditCommittedSubframeStep(
				        stepped, !g_netOps.empty(), !g_netOps.empty() && g_netOps.back().rollingBack)) [[unlikely]]
				{
					if (harnessOverrideUsed)
						sfRt.core.NotifyHarnessOverrideFrame(sampledDueNs);
					else if (localIn.hasRawGC)
						sfRt.core.ObserveCommittedLocalInput(sampledDueNs, localIn.rawGC);
				}
			}
			if (stepped)
			{
				const bool wasResim = g_resimulating.load(std::memory_order_relaxed);
				g_netOpCursor = 0;
				g_activeNetOp = g_netOps[0];
				g_hasActiveNetOp = true;
				g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
				g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
				VulkanShaderObs::SetInMatchCombatWindow(VulkanShaderObs::ComputeInMatchCombatWindow(
					true, true, g_simFrame, OnlinePlugin::ShouldForceSyncPipelineCompile(),
					VulkanShaderObs::IsMatchResultEntered() || VulkanShaderObs::IsSpeculativeResultPaused()));
				const bool isResim = g_activeNetOp.rollingBack || (g_netOps.size() > 1);
				uint32_t resimOpsInBatch = 0u;
				for (size_t i = 0; i < g_netOps.size(); ++i)
				{
					if (g_netOps[i].rollingBack || (i + 1 < g_netOps.size()))
						++resimOpsInBatch;
				}
				if (isResim)
				{
					g_activeNetRollbackDepth = wasResim
						? (g_activeNetRollbackDepth + resimOpsInBatch)
						: resimOpsInBatch;
				}
				g_resimulating.store(isResim, std::memory_order_relaxed);
				if ((wasResim || didLoad) && !isResim)
				{
					if (wasResim)
						nsyshid::GameCubeAdapterDevice::SyncHostRumbleFromState();
					const uint32_t depth = (g_activeNetRollbackDepth > 0u) ? g_activeNetRollbackDepth : 1u;
					g_activeNetRollbackDepth = 0u;
					if (OnlinePlugin::IsRollbackFreeAudioActive())
						NotifyHostAudioRollbackBurst(depth);
					else
						NotifyHostAudioDiscontinuity(depth);
				}
				if (!isResim)
				{
					g_activeLiveFrameDueNs = GetCurrentFrameDueNs();
					g_activeLiveCpuThrottleSlackNs = g_net.LastPaceThrottleSlackNs();
					BeginLiveNetPresentedFrame(g_activeLiveFrameDueNs, g_activeLiveCpuThrottleSlackNs);
				}
				OnlinePlugin::OnRollbackFrameBegin(g_activeNetOp.frame, isResim);
			}
			else if (g_net.HasPeerDisconnected())
			{
				VulkanShaderObs::SetInMatchCombatWindow(false);
				g_hasActiveNetOp = false;
				g_activeNetRollbackDepth = 0u;
				g_netOps.clear();
				g_netOpCursor = 0;
				g_resimulating.store(false, std::memory_order_release);
				ResetPresentedFrameTimings();
				ResetLiveFrameGpuSwapTracking();
			}
			return;
		}

		// Advance simulation frame counter & capture frame delta snapshot.
		g_simFrame++;
		FrameSnapshot snap = TakeSnapshotSlot();
		CaptureSnapshot(snap, coreIndex, true);
		g_history.push_back(std::move(snap));
		TrimHistory();

		// Drive automated self-rollback verification & stress test if enabled.
		switch (g_test.phase)
		{
		case TestPhase::RunA:
			if (g_simFrame == g_test.baseSimFrame + 1)
			{
				g_test.hashRamA1 = g_cow.HashResidentRam();
				const uint64_t incA1 = g_cow.GetRamXorHash();
				g_test.hashThrA1 = coreinit::Rollback_HashThreads();
				g_test.vcycA1 = g_virtualCycles.load(std::memory_order_relaxed);
				g_cow.CaptureTouchedPages(g_history.front().cowSnapId, g_test.refPagesA1);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunA frame 1: ramHash=0x{:016x} incHash=0x{:016x} ({}) thrHash=0x{:016x} vcyc={} coreIdx={} hot={}",
					g_test.hashRamA1, incA1, incA1 == g_test.hashRamA1 ? "EXACT" : "DIFF",
					g_test.hashThrA1, g_test.vcycA1, coreIndex, g_cow.HotPageCount());
			}
			if (g_simFrame >= g_test.baseSimFrame + 8)
			{
				g_test.hashRamA = g_cow.HashResidentRam();
				const uint64_t incA = g_cow.GetRamXorHash();
				g_test.hashThrA = coreinit::Rollback_HashThreads();
				g_cow.CaptureTouchedPages(g_history.front().cowSnapId, g_test.refPagesA);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunA finished frame {}: ramHash=0x{:016x} incHash=0x{:016x} ({}) thrHash=0x{:016x} touchedPages={}",
					g_simFrame, g_test.hashRamA, incA, incA == g_test.hashRamA ? "EXACT" : "DIFF",
					g_test.hashThrA, g_test.refPagesA.size());
				if (!RestoreToFrame(g_test.baseSimFrame, coreIndex, true))
				{
					cemuLog_log(LogType::Force, "[RollbackTest] ERROR: RestoreToFrame(S0) failed!");
					g_test.phase = TestPhase::Done;
					return;
				}
				g_test.phase = TestPhase::RunBVerify;
				g_resimulating.store(true, std::memory_order_relaxed);
			}
			break;

		case TestPhase::RunBVerify:
			if (g_simFrame == g_test.baseSimFrame + 1)
			{
				const uint64_t hr1 = g_cow.HashResidentRam();
				const uint64_t incB1 = g_cow.GetRamXorHash();
				const uint64_t ht1 = coreinit::Rollback_HashThreads();
				const uint64_t vc1 = g_virtualCycles.load(std::memory_order_relaxed);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunB frame 1: ramHash=0x{:016x} ({}) incHash=0x{:016x} ({}) thrHash=0x{:016x} ({}) vcyc={} (d={}) hot={}",
					hr1, hr1 == g_test.hashRamA1 ? "MATCH" : "DIFF",
					incB1, incB1 == hr1 ? "EXACT" : "DIFF",
					ht1, ht1 == g_test.hashThrA1 ? "MATCH" : "DIFF",
					vc1, (int64_t)(vc1 - g_test.vcycA1), g_cow.HotPageCount());
				if (hr1 != g_test.hashRamA1)
					g_cow.LogRamDiff(g_test.refPagesA1);
			}
			if (g_simFrame == g_test.baseSimFrame + 7)
			{
				// Render the final frame (frame 8) normally to match RunA's GPU state too.
				g_resimulating.store(false, std::memory_order_relaxed);
			}
			else if (g_simFrame >= g_test.baseSimFrame + 8)
			{
				g_resimulating.store(false, std::memory_order_relaxed);
				const uint64_t hashRamB = g_cow.HashResidentRam();
				const uint64_t incB = g_cow.GetRamXorHash();
				const uint64_t hashThrB = coreinit::Rollback_HashThreads();
				const bool ramOk = (hashRamB == g_test.hashRamA);
				const bool incOk = (incB == hashRamB);
				const bool thrOk = (hashThrB == g_test.hashThrA);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunBVerify frame {}: ramHash=0x{:016x} ({}) incHash=0x{:016x} ({}) thrHash=0x{:016x} ({})",
					g_simFrame, hashRamB, ramOk ? "EXACT MATCH" : "MISMATCH",
					incB, incOk ? "EXACT" : "DIFF",
					hashThrB, thrOk ? "EXACT MATCH" : "MISMATCH");
				if (!ramOk)
					g_cow.LogRamDiff(g_test.refPagesA);

				// Proceed to Phase 2: divergent-input rollback from S0.
				if (RestoreToFrame(g_test.baseSimFrame, coreIndex, true))
				{
					g_test.phase = TestPhase::RunCDiverge;
					g_resimulating.store(true, std::memory_order_relaxed);
				}
				else
				{
					g_test.phase = TestPhase::Done;
				}
			}
			break;

		case TestPhase::RunCDiverge:
			if (g_simFrame == g_test.baseSimFrame + 7)
			{
				g_resimulating.store(false, std::memory_order_relaxed);
			}
			else if (g_simFrame >= g_test.baseSimFrame + 8)
			{
				g_resimulating.store(false, std::memory_order_relaxed);
				const uint64_t hashRamC = g_cow.HashResidentRam();
				const uint64_t hashThrC = coreinit::Rollback_HashThreads();
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 2 RunCDiverge frame {}: ramHash=0x{:016x} (diverged={}) thrHash=0x{:016x}",
					g_simFrame, hashRamC, hashRamC != g_test.hashRamA ? "YES" : "NO", hashThrC);

				// Enter Phase 3: continuous 4-frame rollback stress test for 360 frames (30 rollbacks).
				g_test.phase = TestPhase::StressLoop;
				g_test.stressFramesDone = 0;
				g_test.stressRollbacksDone = 0;
				g_test.resimTargetFrame = 0;
				g_test.divergeInput = false;
				g_test.compiledAtStressStart = PoyoBridge::GetCompiledCount();
			}
			break;

		case TestPhase::StressLoop:
			if (g_resimulating.load(std::memory_order_relaxed))
			{
				const uint64_t nowNs = NowNs();
				if (g_test.resimFrameIdx < 3 && g_test.resimPrevFrameNs != 0)
					g_test.resimFrameMs[g_test.resimFrameIdx].push_back(static_cast<double>(nowNs - g_test.resimPrevFrameNs) / 1e6);
				g_test.resimFrameIdx++;
				g_test.resimPrevFrameNs = nowNs;
				if (g_simFrame + 1 >= g_test.resimTargetFrame)
				{
					// Last resim frame renders normally
					g_resimulating.store(false, std::memory_order_relaxed);
				}
				return;
			}
			if (g_test.resimTargetFrame != 0 && g_simFrame >= g_test.resimTargetFrame)
			{
				const uint64_t nowNs = NowNs();
				const double ms = static_cast<double>(nowNs - g_test.resimStartNs) / 1e6;
				g_test.resim4Ms.push_back(ms);
				if (g_test.resimPrevFrameNs != 0)
				{
					const double f4Total = static_cast<double>(nowNs - g_test.resimPrevFrameNs) / 1e6;
					g_test.render1GpuWaitMs.push_back(g_test.lastGpuWaitMs);
					g_test.resimFrameMs[3].push_back(std::max(0.0, f4Total - g_test.lastGpuWaitMs));
					g_test.resimPrevFrameNs = 0;
				}
				g_test.resimTargetFrame = 0;
				g_test.divergeInput = false;
				g_test.stressRollbacksDone++;
				if (g_test.stressRollbacksDone >= 30)
				{
					double meanDirty = 0, meanBytes = 0, meanFaults = 0;
					for (size_t p : g_test.dirtyPages) meanDirty += static_cast<double>(p);
					for (size_t b : g_test.bytesLogged) meanBytes += static_cast<double>(b);
					for (uint32_t f : g_test.faults) meanFaults += static_cast<double>(f);
					if (!g_test.dirtyPages.empty()) meanDirty /= g_test.dirtyPages.size();
					if (!g_test.bytesLogged.empty()) meanBytes /= g_test.bytesLogged.size();
					if (!g_test.faults.empty()) meanFaults /= g_test.faults.size();
					const auto& cc = g_cow.GetCounters();
					cemuLog_log(LogType::Force,
						"[RollbackTest] Phase 3 StressLoop COMPLETE ({} x 4-frame rollbacks | {} {}T): "
						"save_ms mean={:.3f} p50={:.3f} p95={:.3f} (cow_p50={:.3f} hle_p50={:.3f}) | "
						"dirtyPg={:.0f} logged={:.1f} KiB/f faults/f={:.2f} hot={} | "
						"restore_ms mean={:.3f} p50={:.3f} p95={:.3f} (cow_p50={:.3f} hle_p50={:.3f} clean={}/{}) | "
						"4f_resim_ms mean={:.2f} p50={:.2f} p95={:.2f} (preGpuW_p50={:.2f}/p95={:.2f} f1={:.2f} f2={:.2f} f3={:.2f} f4_cpu={:.2f} f4_gpuW={:.2f} +jit={})",
						g_test.stressRollbacksDone, g_cow.ActiveSimdName(), g_cow.ActiveWorkerCount(),
						Mean(g_test.saveMs), Pct(g_test.saveMs, 0.5), Pct(g_test.saveMs, 0.95),
						Pct(g_test.saveCowMs, 0.5), Pct(g_test.saveHleMs, 0.5),
						meanDirty, meanBytes / 1024.0, meanFaults, g_cow.HotPageCount(),
						Mean(g_test.restoreMs), Pct(g_test.restoreMs, 0.5), Pct(g_test.restoreMs, 0.95),
						Pct(g_test.restoreCowMs, 0.5), Pct(g_test.restoreHleMs, 0.5),
						cc.cleanRestores, cc.restores,
						Mean(g_test.resim4Ms), Pct(g_test.resim4Ms, 0.5), Pct(g_test.resim4Ms, 0.95),
						Pct(g_test.preRestoreGpuWaitMs, 0.5), Pct(g_test.preRestoreGpuWaitMs, 0.95),
						Pct(g_test.resimFrameMs[0], 0.5), Pct(g_test.resimFrameMs[1], 0.5),
						Pct(g_test.resimFrameMs[2], 0.5), Pct(g_test.resimFrameMs[3], 0.5),
						Pct(g_test.render1GpuWaitMs, 0.5),
						PoyoBridge::GetCompiledCount() - g_test.compiledAtStressStart);
					if (const char* hmPath = std::getenv("CEMU_COW_HEATMAP_OUT"); hmPath && hmPath[0])
						g_cow.DumpDirtyHeatmap(hmPath);
					if (PoyoBridge::IsEnabled())
						PoyoBridge::LogResimSkipStats();
					g_test.phase = TestPhase::Done;
					if (const char* ae = std::getenv("CEMU_ROLLBACK_TEST_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
						std::_Exit(0);
					return;
				}
			}
			g_test.stressFramesDone++;
			if (g_test.stressFramesDone % 12 == 0 && g_simFrame >= 12)
			{
				const uint64_t target = g_simFrame - 4;
				g_test.resimTargetFrame = g_simFrame;
				g_test.baseSimFrame = target;
				g_test.divergeInput = true;
				g_test.resimStartNs = NowNs();
				if (RestoreToFrame(target, coreIndex, true))
				{
					g_test.resimFrameIdx = 0;
					g_test.resimPrevFrameNs = NowNs();
					g_resimulating.store(true, std::memory_order_relaxed);
				}
			}
			break;

		case TestPhase::FuzzLoop:
		{
			if (g_fuzz.inRollback)
			{
				// Optional mid-resim chained rollback (tests nested rollbacks before reaching origin!)
				if (g_fuzz.rbWillChain && g_simFrame == g_fuzz.rbChainTriggerFrame)
				{
					g_fuzz.rbWillChain = false;
					const uint64_t target2 = (g_fuzz.rbOriginFrame > g_fuzz.rbChainTargetDepth)
						? (g_fuzz.rbOriginFrame - g_fuzz.rbChainTargetDepth)
						: 0;
					if (target2 >= g_history.front().simFrame && RestoreToFrame(target2, coreIndex, true))
					{
						g_fuzz.chainedRollbacks++;
						g_resimulating.store(g_simFrame + 1 < g_fuzz.rbOriginFrame, std::memory_order_relaxed);
						return;
					}
				}
				if (g_simFrame < g_fuzz.rbOriginFrame)
				{
					if (g_simFrame + 1 >= g_fuzz.rbOriginFrame)
						g_resimulating.store(false, std::memory_order_relaxed);
					return;
				}
				// Reached rbOriginFrame (rendered normally): finish rollback & verify bit-exactness!
				const double ms = static_cast<double>(NowNs() - g_fuzz.rbStartNs) / 1e6;
				if (g_fuzz.rbDepth < 16)
					g_fuzz.depthResimMs[g_fuzz.rbDepth].push_back(ms);
				g_resimulating.store(false, std::memory_order_relaxed);
				g_fuzz.inRollback = false;
				g_fuzz.totalRollbacks++;
				if (g_fuzz.rbDepth < 16)
					g_fuzz.depthCounts[g_fuzz.rbDepth]++;

				if (g_fuzz.verify)
				{
					const uint64_t newRam = g_cow.HashResidentRam();
					const uint64_t newInc = g_cow.GetRamXorHash();
					const uint64_t newThr = coreinit::Rollback_HashThreads();
					const uint64_t newVcyc = g_virtualCycles.load(std::memory_order_relaxed);
					const bool incOk = (newInc == newRam);
					const bool allOk = (newRam == g_fuzz.refRamHash) && (newThr == g_fuzz.refThrHash) &&
					                   (newVcyc == g_fuzz.refVcyc) && incOk;
					if (!incOk)
						g_fuzz.incHashMismatches++;
					if (OnlinePlugin::GetActive() != nullptr)
					{
						const uint32_t newGpChk = OnlinePlugin::ComputeGameplayChecksum(static_cast<int32_t>(g_simFrame));
						if (newGpChk == g_fuzz.refGpChk)
							g_fuzz.gpVerifyPassed++;
						else
						{
							g_fuzz.gpVerifyFailed++;
							cemuLog_log(LogType::Force,
								"[RollbackFuzz] GP MISMATCH at frame={} depth={}: gp=0x{:08x} (ref=0x{:08x})",
								g_simFrame, g_fuzz.rbDepth, newGpChk, g_fuzz.refGpChk);
						}
					}
					if (allOk)
					{
						g_fuzz.verifyPassed++;
					}
					else
					{
						g_fuzz.verifyFailed++;
						cemuLog_log(LogType::Force,
							"[RollbackFuzz] MISMATCH at frame={} depth={}: ram=0x{:016x} (ref=0x{:016x}) inc=0x{:016x} thr=0x{:016x} (ref=0x{:016x}) vcyc={} (ref={})",
							g_simFrame, g_fuzz.rbDepth, newRam, g_fuzz.refRamHash, newInc, newThr, g_fuzz.refThrHash, newVcyc, g_fuzz.refVcyc);
						if (newRam != g_fuzz.refRamHash && !g_fuzz.refPages.empty())
							g_cow.LogRamDiff(g_fuzz.refPages);
					}
					g_fuzz.refPages.clear();
				}
			}

			// Optional deterministic checkpoints (for comparing baseline vs excluded-range runs)
			for (uint64_t ck : g_fuzz.checkpoints)
			{
				if (g_simFrame == ck)
				{
					const uint64_t rh = g_cow.HashResidentRam();
					const uint64_t ih = g_cow.GetRamXorHash();
					const uint64_t th = coreinit::Rollback_HashThreads();
					cemuLog_log(LogType::Force,
						"[RollbackCheckpoint] frame={} ramHash=0x{:016x} incHash=0x{:016x} ({}) thrHash=0x{:016x} vcyc={} hot={}",
						g_simFrame, rh, ih, rh == ih ? "EXACT" : "DIFF", th,
						g_virtualCycles.load(std::memory_order_relaxed), g_cow.HotPageCount());
				}
			}

			if (g_simFrame >= g_fuzz.targetFrames)
			{
				double meanDirty = 0, meanBytes = 0, meanFaults = 0;
				for (size_t p : g_test.dirtyPages) meanDirty += static_cast<double>(p);
				for (size_t b : g_test.bytesLogged) meanBytes += static_cast<double>(b);
				for (uint32_t f : g_test.faults) meanFaults += static_cast<double>(f);
				if (!g_test.dirtyPages.empty()) meanDirty /= g_test.dirtyPages.size();
				if (!g_test.bytesLogged.empty()) meanBytes /= g_test.bytesLogged.size();
				if (!g_test.faults.empty()) meanFaults /= g_test.faults.size();
				const auto& cc = g_cow.GetCounters();
				cemuLog_log(LogType::Force,
					"[RollbackFuzz] COMPLETE ({} frames, {} rollbacks [{} chained], verify={}/{}, gpVerify={}/{}, incErr={} | {} {}T): "
					"save_ms mean={:.3f} p50={:.3f} p95={:.3f} (cow_p50={:.3f} hle_p50={:.3f}) | "
					"dirtyPg={:.0f} logged={:.1f} KiB/f faults/f={:.2f} hot={} cooled={} | "
					"restore_ms mean={:.3f} p50={:.3f} p95={:.3f} (cow_p50={:.3f} hle_p50={:.3f} clean={}/{}) +jit={}",
					g_simFrame, g_fuzz.totalRollbacks, g_fuzz.chainedRollbacks,
					g_fuzz.verifyPassed, g_fuzz.verifyPassed + g_fuzz.verifyFailed,
					g_fuzz.gpVerifyPassed, g_fuzz.gpVerifyPassed + g_fuzz.gpVerifyFailed,
					g_fuzz.incHashMismatches,
					g_cow.ActiveSimdName(), g_cow.ActiveWorkerCount(),
					Mean(g_test.saveMs), Pct(g_test.saveMs, 0.5), Pct(g_test.saveMs, 0.95),
					Pct(g_test.saveCowMs, 0.5), Pct(g_test.saveHleMs, 0.5),
					meanDirty, meanBytes / 1024.0, meanFaults, g_cow.HotPageCount(), cc.pagesCooled,
					Mean(g_test.restoreMs), Pct(g_test.restoreMs, 0.5), Pct(g_test.restoreMs, 0.95),
					Pct(g_test.restoreCowMs, 0.5), Pct(g_test.restoreHleMs, 0.5),
					cc.cleanRestores, cc.restores,
					PoyoBridge::GetCompiledCount() - g_test.compiledAtStressStart);
				for (uint32_t d = 1; d <= g_fuzz.maxDepth && d < 16; ++d)
				{
					if (g_fuzz.depthCounts[d] > 0)
					{
						cemuLog_log(LogType::Force,
							"[RollbackFuzz]   depth={}f: count={} resim_ms mean={:.2f} p50={:.2f} p95={:.2f} max={:.2f}",
							d, g_fuzz.depthCounts[d],
							Mean(g_fuzz.depthResimMs[d]), Pct(g_fuzz.depthResimMs[d], 0.5),
							Pct(g_fuzz.depthResimMs[d], 0.95), Pct(g_fuzz.depthResimMs[d], 1.0));
					}
				}
				if (const char* hmPath = std::getenv("CEMU_COW_HEATMAP_OUT"); hmPath && hmPath[0])
					g_cow.DumpDirtyHeatmap(hmPath);
				if (PoyoBridge::IsEnabled())
					PoyoBridge::LogResimSkipStats();
				g_test.phase = TestPhase::Done;
				if (const char* ae = std::getenv("CEMU_ROLLBACK_TEST_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
				{
					TCL::Rollback_WaitGpuIdle();
					std::_Exit(g_fuzz.verifyFailed == 0 ? 0 : 2);
				}
				return;
			}

			if (!g_fuzz.noRollback && g_simFrame >= g_fuzz.nextRollbackFrame && g_history.size() > g_fuzz.maxDepth + 1)
			{
				const uint32_t depth = 1u + static_cast<uint32_t>(g_fuzz.NextRng() % g_fuzz.maxDepth);
				const uint64_t target = g_simFrame - depth;
				const uint64_t stride = 4u + (g_fuzz.NextRng() % 13u); // next rollback in 4..16 frames
				g_fuzz.nextRollbackFrame = g_simFrame + stride;

				if (g_fuzz.verify)
				{
					g_fuzz.refRamHash = g_cow.HashResidentRam();
					g_fuzz.refIncHash = g_cow.GetRamXorHash();
					if (g_fuzz.refIncHash != g_fuzz.refRamHash)
					{
						g_fuzz.incHashMismatches++;
						cemuLog_log(LogType::Force, "[RollbackFuzz] PRE-RB INC HASH DIFF at frame={}: ram=0x{:016x} inc=0x{:016x}",
							g_simFrame, g_fuzz.refRamHash, g_fuzz.refIncHash);
					}
					g_fuzz.refThrHash = coreinit::Rollback_HashThreads();
					g_fuzz.refVcyc = g_virtualCycles.load(std::memory_order_relaxed);
					g_fuzz.refGpChk = OnlinePlugin::GetActive()
						? OnlinePlugin::ComputeGameplayChecksum(static_cast<int32_t>(g_simFrame))
						: 0u;
					// Capture touched pages only on first few or if we ever see a mismatch (kept lightweight)
					if (g_fuzz.verifyFailed > 0 || g_fuzz.totalRollbacks < 3)
						g_cow.CaptureTouchedPages(g_history.front().cowSnapId, g_fuzz.refPages);
				}

				g_fuzz.rbOriginFrame = g_simFrame;
				g_fuzz.rbDepth = depth;
				g_fuzz.rbWillChain = (depth >= 3) && ((g_fuzz.NextRng() % 100u) < g_fuzz.chainPct);
				if (g_fuzz.rbWillChain)
				{
					const uint32_t adv = 1u + static_cast<uint32_t>(g_fuzz.NextRng() % (depth - 1u));
					g_fuzz.rbChainTriggerFrame = target + adv;
					g_fuzz.rbChainTargetDepth = 1u + static_cast<uint32_t>(g_fuzz.NextRng() % g_fuzz.maxDepth);
				}
				g_fuzz.rbStartNs = NowNs();
				if (RestoreToFrame(target, coreIndex, true))
				{
					g_fuzz.inRollback = true;
					g_resimulating.store(g_simFrame + 1 < g_fuzz.rbOriginFrame, std::memory_order_relaxed);
				}
			}
			break;
		}

		default:
			break;
		}
	}
}
