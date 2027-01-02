// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/Smash4/Smash4Spectate.h"

#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "smash4_online/guest_layout.h"
#include "smash4_online/kpad_codec.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/nametag_filter.h"
#include "smash4_online/replay_format.h"
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
#include "Cafe/Online/ForGlory/CoreBackendRoomWatch.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cemu/Logging/CemuLogging.h"
#include "audio/IAudioAPI.h"
#include "config/LaunchSettings.h"
#include <shared_mutex>
#endif

#include <picojson.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace Smash4Spectate
{
	namespace
	{
		namespace fs = std::filesystem;

		constexpr uint64_t kCommPollIntervalMs = 150u;
		constexpr uint64_t kChatPollIntervalMs = 200u;
		constexpr uint64_t kStatusWriteIntervalMs = 200u;
		constexpr size_t kMaxSmallJsonBytes = 512u * 1024u;
		constexpr size_t kTailReadChunkBytes = 64u * 1024u;
		constexpr size_t kMaxChatOutboxEntries = 64u;
		constexpr size_t kMaxRoomWatchQueuedGames = 4u;
		constexpr size_t kMaxRoomWatchBufferedBytesPerGame = 8u * 1024u * 1024u;

		struct HostAudioMuteGuard
		{
			mutable std::mutex mtx;
			bool muted = false;
			int32_t savedTvVol = 50;
			int32_t savedPadVol = 0;
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
			IAudioAPI* appliedTvPtr = nullptr;
			IAudioAPI* appliedPadPtr = nullptr;
#endif

			bool IsMuted() const noexcept
			{
				std::lock_guard lk(mtx);
				return muted;
			}

			void ApplyLocked() noexcept
			{
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
				std::shared_lock lock(g_audioMutex);
				if (muted)
				{
					IAudioAPI* tvNow = g_tvAudio.get();
					if (tvNow && tvNow != appliedTvPtr)
					{
						savedTvVol = tvNow->GetVolume();
						tvNow->SetVolume(0);
						appliedTvPtr = tvNow;
					}
					else if (tvNow && tvNow->GetVolume() != 0)
					{
						tvNow->SetVolume(0);
					}
					IAudioAPI* padNow = g_padAudio.get();
					if (padNow && padNow != appliedPadPtr)
					{
						savedPadVol = padNow->GetVolume();
						padNow->SetVolume(0);
						appliedPadPtr = padNow;
					}
					else if (padNow && padNow->GetVolume() != 0)
					{
						padNow->SetVolume(0);
					}
				}
				else
				{
					IAudioAPI* tvNow = g_tvAudio.get();
					if (tvNow && tvNow == appliedTvPtr)
						tvNow->SetVolume(savedTvVol);
					appliedTvPtr = nullptr;
					IAudioAPI* padNow = g_padAudio.get();
					if (padNow && padNow == appliedPadPtr)
						padNow->SetVolume(savedPadVol);
					appliedPadPtr = nullptr;
				}
#endif
			}

			void SetMuted(bool wantMuted) noexcept
			{
				std::lock_guard lk(mtx);
				if (muted == wantMuted)
				{
					if (muted)
						ApplyLocked();
					return;
				}
				muted = wantMuted;
				ApplyLocked();
			}
		};
		HostAudioMuteGuard g_hostAudioMute{};

		std::atomic<bool> g_useTestClockAtomic{ false };
		std::atomic<uint64_t> g_testClockMsAtomic{ 0u };
		std::atomic<int> g_testUnownedDlcStageMaskAtomic{ -1 };

		uint8_t ResolveLocalSpectateUnownedDlcStageMask() noexcept
		{
			const int overrideMask = g_testUnownedDlcStageMaskAtomic.load(std::memory_order_acquire);
			if (overrideMask >= 0)
				return static_cast<uint8_t>(overrideMask & 0xFF);
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
			return Smash4Online::Detail::GetLocalUnownedDlcStageMask();
#else
			return Smash4Online::ParseLocalHasDlcFromEnv(std::getenv("FORGLORY_HAS_DLC"))
				? 0u
				: Smash4Online::kAllDlcStagesUnownedMask;
#endif
		}

		uint64_t SteadyNowMs() noexcept
		{
			if (g_useTestClockAtomic.load(std::memory_order_acquire))
				return g_testClockMsAtomic.load(std::memory_order_acquire);
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		uint64_t SteadyNowNs() noexcept
		{
			if (g_useTestClockAtomic.load(std::memory_order_acquire))
				return g_testClockMsAtomic.load(std::memory_order_acquire) * 1'000'000ull;
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		std::string MakeProcessRunId()
		{
			const uint64_t nowMs = SteadyNowMs();
			char buf[48]{};
			std::snprintf(buf, sizeof(buf), "cemu-spectate-%llx", static_cast<unsigned long long>(nowMs));
			return std::string(buf);
		}

		bool ReadFileBounded(const fs::path& p, size_t maxBytes, std::string& out)
		{
			out.clear();
			std::error_code ec;
			if (!fs::exists(p, ec) || ec)
				return false;
			const auto sz = fs::file_size(p, ec);
			if (ec || sz == 0u || sz > maxBytes)
				return false;
			std::ifstream f(p, std::ios::binary);
			if (!f.is_open())
				return false;
			out.resize(static_cast<size_t>(sz));
			f.read(out.data(), static_cast<std::streamsize>(out.size()));
			const auto got = static_cast<size_t>(std::max<std::streamsize>(0, f.gcount()));
			out.resize(got);
			return !out.empty();
		}

		bool IsSymlinkOrReparsePoint(const fs::path& p) noexcept
		{
			std::error_code ec;
			const auto st = fs::symlink_status(p, ec);
			if (!ec && st.type() == fs::file_type::symlink)
				return true;
#if defined(_WIN32)
			const DWORD attrs = ::GetFileAttributesW(p.c_str());
			if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)
				return true;
#endif
			return false;
		}

		bool PathComponentEquals(const fs::path& a, const fs::path& b) noexcept
		{
#if defined(_WIN32)
			const std::wstring wa = a.native();
			const std::wstring wb = b.native();
			if (wa.size() != wb.size())
				return false;
			for (size_t i = 0u; i < wa.size(); ++i)
			{
				wchar_t ca = wa[i];
				wchar_t cb = wb[i];
				if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
				if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
				if (ca != cb)
					return false;
			}
			return true;
#else
			return a.native() == b.native();
#endif
		}

		bool WriteFileAtomic(const fs::path& target, std::string_view content)
		{
			if (target.empty() || IsSymlinkOrReparsePoint(target))
				return false;
			std::error_code ec;
			if (target.has_parent_path())
			{
				if (IsSymlinkOrReparsePoint(target.parent_path()))
					return false;
				fs::create_directories(target.parent_path(), ec);
			}
			static std::atomic<uint64_t> s_tmpCounter{ 0u };
			const uint64_t seq = s_tmpCounter.fetch_add(1u, std::memory_order_relaxed) + 1u;
			const fs::path tmpPath = target.parent_path() /
				(target.filename().string() + ".tmp-" + std::to_string(seq));
			{
				std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
				if (!out.is_open())
					return false;
				out.write(content.data(), static_cast<std::streamsize>(content.size()));
				out.flush();
				if (!out.good())
				{
					out.close();
					fs::remove(tmpPath, ec);
					return false;
				}
			}
			fs::rename(tmpPath, target, ec);
			if (ec)
			{
				// Windows rename cannot overwrite an existing target on older stdlib builds;
				// fall back to remove + rename cleanly.
				std::error_code ec2;
				fs::remove(target, ec2);
				ec.clear();
				fs::rename(tmpPath, target, ec);
				if (ec)
				{
					fs::remove(tmpPath, ec2);
					return false;
				}
			}
			return true;
		}

		uint64_t Fnv1a64(std::string_view sv) noexcept
		{
			uint64_t h = 14695981039346656037ULL;
			for (unsigned char c : sv)
			{
				h ^= static_cast<uint64_t>(c);
				h *= 1099511628211ULL;
			}
			return h;
		}

		int SafeIntFromDouble(double raw, int lo, int hi, int fallback) noexcept
		{
			if (!std::isfinite(raw))
				return fallback;
			if (raw < static_cast<double>(lo))
				return lo;
			if (raw > static_cast<double>(hi))
				return hi;
			return static_cast<int>(raw);
		}

		struct ChatOutboxEntry
		{
			uint64_t seq = 0u;
			std::string stream;
			enum class Kind : uint8_t
			{
				kSend = 0,
				kHide = 1,
				kReport = 2,
				kList = 3,
			} kind = Kind::kSend;
			std::string text;
			std::string targetUid;
			bool hidden = false;
			uint64_t reportLineId = 0u;
			bool listNext = false;
		};

		struct RoomWatchGameBuffer
		{
			uint32_t gameNumber = 1u;
			bool cut = false;
			bool hasLastChunkSeq = false;
			uint32_t lastChunkSeq = 0u;
			bool hasEndChunk = false;
			std::deque<std::vector<uint8_t>> chunks;
			size_t bufferedBytes = 0u;
		};

		struct SpectateState
		{
			std::mutex mtx;
			std::condition_variable bufferWaitCv;
			bool enabled = false;
			SpectateMode mode = SpectateMode::kNone;
			fs::path commPath;
			std::string runId;

			CommConfig comm{};
			bool hasComm = false;
			uint64_t lastCommHash = 0u;
			uint64_t lastCommPollMs = 0u;

			// In-process RoomWatch stream state (zero disk files, bounded in-memory queues).
			std::string roomWatchCode;
			std::string roomWatchStreamId;
			std::vector<RoomWatchGameBuffer> rwGames;
			uint64_t rwBytesFed = 0ull;
			bool rwStreamOver = false;
			bool rwFatalError = false;
			std::string rwErrorMessage;
			bool rwExitPending = false;
			std::string rwExitNotice;
			bool rwHasLeftCss = false;
			bool rwInRoom = true;
			bool rwLocalSittingOut = true;
			bool rwLocalWatching = true;
			bool rwLocalInGame = false;
			bool rwAnyPeerInGame = true;

			size_t activeQueueIndex = 0u;
			std::string activeFilePath;
			uint64_t activeFileOffset = 0u;
			uint32_t activeGameNumber = 1u;

			smash4_online::SpectateClient client;
			bool baseSnapshotReady = false;
			bool hasLaunchedAnyBaseGame = false;
			bool matchLaunchedForCurrentFile = false;
			bool matchSimStarted = false;
			bool dlcStageStandby = false;
			bool dlcStageColdBlocked = false;
			uint16_t dlcStandbyStageId = 0u;
			std::string dlcColdBlockError;
			bool bootCssDispatched = false;
			bool forceCatchUp = false;
			bool userDroppedCatchUp = false;
			bool exitRequested = false;
			bool closeTriggered = false;
			EndCountdownState endCountdown{};
			WaitingExplainerState waitingExplainer{};
			CatchupProgressState catchupProgress{};
			bool statusDirty = true;
			uint64_t lastStatusWriteMs = 0u;
			std::string lastWrittenStatusState;

			// Active deterministic frame slot for Smash4InputRouter injection.
			bool hasActiveStep = false;
			int32_t activeFrameIndex = -1;
			int32_t lastVerifiedCrcFrame = -1;
			bool desyncLoggedForCurrentGame = false;
			uint8_t activeStageId = 0u;
			uint8_t activeStageForm = 0u;
			uint16_t activeHandicapPct = 0u;
			std::array<uint8_t, 8> activeHandicapIdxs{};
			uint8_t activePortsMask = 0u;
			uint8_t activeGcMask = 0u;
			uint8_t denseSlotCount = 0u;
			std::array<uint8_t, 8> denseToGuestSlot{ 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u };
			std::array<smash4_online::PadType, 8> activeSlotPadTypes{};
			std::array<wiiunet::smash4::Smash4Pad, 8> activeRawPads{};
			std::array<GameCube::PadStatus, 8> activeGcPads{};
			std::array<uint32_t, 8> prevVpadHold{};
			std::array<uint32_t, 8> activeVpadHold{};
			std::array<uint32_t, 8> activeVpadTrig{};
			std::array<uint32_t, 8> activeVpadRelease{};
			uint32_t catchupFrameCounter = 0u;
			bool wasBuffering = false;
			bool wasFastForward = false;
			PacingStateForTest lastPacing{};

			// Overlay & Chat IPC state.
			OverlaySnapshot overlay{};
			ChatSnapshot chat{};
			uint64_t lastChatPollMs = 0u;
			uint64_t lastChatFileHash = 0u;
			uint64_t lastSpecListFileHash = 0u;
			uint64_t nextOutboxSeq = 1u;
			std::vector<ChatOutboxEntry> chatOutbox;

			// Multiview 2x2 caster cell placement (<comm>.window.json) & overlay requests.
			bool multiviewEnabled = false;
			std::filesystem::path windowPlacementPath;
			uint64_t lastWindowFileHash = 0u;
			bool hasWindowPlacement = false;
			MultiviewWindowPlacement lastWindowPlacement{};
			uint64_t lastAppliedRaise = 0u;
			uint64_t multiviewRequestSeq = 0u;
			std::string multiviewRequestAction;
		};

		SpectateState g_sp;
		std::atomic<bool> g_enabledAtomic{ false };
		std::atomic<bool> g_multiviewAtomic{ false };
		std::atomic<bool> g_multiviewZoomedAtomic{ false };
		std::atomic<uint8_t> g_modeAtomic{ static_cast<uint8_t>(SpectateMode::kNone) };
		std::atomic<bool> g_activeMatchPlaybackAtomic{ false };
		std::atomic<bool> g_muteAudioCatchupAtomic{ false };
		std::atomic<bool> g_skipPresentCatchupAtomic{ false };
		std::atomic<bool> g_shutdownRequestedAtomic{ false };
		std::atomic<bool> g_roomWatchExitPendingAtomic{ false };
		std::atomic<BufferingRepaintCallback> g_bufferingRepaintCb{ nullptr };
		std::atomic<RoomWatchPumpCallback> g_roomWatchPumpCb{ nullptr };

		bool IsRoomWatchLocked() noexcept
		{
			return g_sp.mode == SpectateMode::kInProcessRoomWatch;
		}

		void PumpRoomWatchStateUnlocked(std::unique_lock<std::mutex>& lk)
		{
			if (!IsRoomWatchLocked())
				return;
			const auto pumpCb = g_roomWatchPumpCb.load(std::memory_order_acquire);
			if (!pumpCb)
				return;
			lk.unlock();
			pumpCb();
			lk.lock();
		}

		size_t ActiveQueueCountLocked() noexcept
		{
			return IsRoomWatchLocked() ? g_sp.rwGames.size() : g_sp.comm.queue.size();
		}

		bool IsStreamOverLocked() noexcept
		{
			return IsRoomWatchLocked() ? g_sp.rwStreamOver : g_sp.comm.streamOver;
		}

		void ApplyDecodedReplayStepLocked(const smash4_online::ReplayCursorStep& step) noexcept
		{
			g_sp.hasActiveStep = true;
			g_sp.activeFrameIndex = step.frame_index;
			const uint8_t count = std::min<uint8_t>(g_sp.denseSlotCount, 8u);
			for (uint8_t denseIdx = 0u; denseIdx < count; ++denseIdx)
			{
				const uint8_t gs = g_sp.denseToGuestSlot[denseIdx];
				if (gs >= 8u)
					continue;
				const auto& pad = step.slots[denseIdx].pad;
				g_sp.activeRawPads[gs] = pad;
				g_sp.activeGcPads[gs] = Smash4PadToGcStatus(pad);
				const uint32_t prev = g_sp.prevVpadHold[gs];
				const uint32_t nextHold = Rollback::MapGcButtonsToVpadDefault(pad.buttons);
				g_sp.activeVpadHold[gs] = nextHold;
				g_sp.activeVpadTrig[gs] = nextHold & ~prev;
				g_sp.activeVpadRelease[gs] = prev & ~nextHold;
				g_sp.prevVpadHold[gs] = nextHold;
			}
		}

		void ArmDenseSlotMapLocked(const smash4_online::MatchSetupPacket& s4ms) noexcept
		{
			g_sp.denseSlotCount = 0u;
			g_sp.activeSlotPadTypes.fill(smash4_online::PadType::kGcc);
			g_sp.prevVpadHold.fill(0u);
			g_sp.activeVpadHold.fill(0u);
			g_sp.activeVpadTrig.fill(0u);
			g_sp.activeVpadRelease.fill(0u);
			g_sp.catchupFrameCounter = 0u;
			for (const auto& mp : s4ms.players)
			{
				if (mp.slot < 8u && g_sp.denseSlotCount < 8u)
				{
					g_sp.denseToGuestSlot[g_sp.denseSlotCount++] = mp.slot;
					g_sp.activeSlotPadTypes[mp.slot] = mp.pad_type;
				}
			}
		}

		bool IsCurrentQueueEntryCutLocked() noexcept
		{
			if (IsRoomWatchLocked())
			{
				if (g_sp.activeQueueIndex < g_sp.rwGames.size())
					return g_sp.rwGames[g_sp.activeQueueIndex].cut;
				return g_sp.rwStreamOver;
			}
			if (g_sp.activeQueueIndex < g_sp.comm.queue.size())
				return g_sp.comm.queue[g_sp.activeQueueIndex].cut;
			return g_sp.hasComm && g_sp.comm.streamOver;
		}

		void ApplyHostAudioMuteLocked(bool wantMutedStandalone,
		                              bool isBuffering,
		                              bool fastForwardCatchup,
		                              bool gameFinished) noexcept
		{
			if (IsRoomWatchLocked())
			{
				g_hostAudioMute.SetMuted(ShouldMuteHostAudioForRoomWatchState(
					g_sp.enabled,
					g_sp.rwHasLeftCss,
					g_sp.matchLaunchedForCurrentFile,
					g_sp.matchSimStarted,
					gameFinished,
					g_sp.dlcStageStandby,
					isBuffering,
					fastForwardCatchup));
			}
			else
			{
				g_hostAudioMute.SetMuted(wantMutedStandalone);
			}
		}

		void EvaluateAndArmRoomWatchExitLocked()
		{
			if (!IsRoomWatchLocked() || !g_sp.enabled || g_sp.rwExitPending)
				return;
			const auto st = g_sp.client.status();
			const bool curCut = IsCurrentQueueEntryCutLocked();
			const bool hasNext = (g_sp.activeQueueIndex + 1u) < g_sp.rwGames.size();
			const bool gameFinished = IsCurrentSpectateGameFinished(
				g_sp.matchLaunchedForCurrentFile,
				st.phase,
				curCut,
				st.buffered_ahead_frames,
				g_sp.baseSnapshotReady,
				st.header_armed,
				g_sp.rwStreamOver,
				hasNext);
			smash4_online::RoomWatchExitInputs ex{};
			ex.active = g_sp.enabled;
			ex.user_requested = g_sp.exitRequested;
			ex.in_room = g_sp.rwInRoom;
			ex.local_sitting_out = g_sp.rwLocalSittingOut;
			ex.local_watching = g_sp.rwLocalWatching;
			ex.local_in_game = g_sp.rwLocalInGame;
			ex.any_peer_in_game = g_sp.rwAnyPeerInGame;
			ex.stream_over = g_sp.rwStreamOver;
			ex.has_next_queued_game = hasNext;
			ex.game_finished = gameFinished;
			ex.has_fatal_error = g_sp.rwFatalError || (st.phase == smash4_online::SpectatePlaybackPhase::kError && !hasNext);
			ex.dlc_stage_standby = g_sp.dlcStageStandby;
			ex.header_armed = st.header_armed;
			ex.buffered_ahead_frames = st.buffered_ahead_frames;
			const auto reason = smash4_online::evaluate_room_watch_exit_reason(ex);
			if (reason == smash4_online::RoomWatchExitReason::kNone)
				return;
			g_sp.rwExitPending = true;
			if (reason == smash4_online::RoomWatchExitReason::kStreamError)
			{
				g_sp.rwExitNotice = !g_sp.rwErrorMessage.empty()
					? g_sp.rwErrorMessage
					: (!st.error_message.empty() ? st.error_message : "Room Watch connection lost.");
			}
			else if (reason == smash4_online::RoomWatchExitReason::kStreamEnded ||
			         reason == smash4_online::RoomWatchExitReason::kRoomReturnedToLobby)
			{
				g_sp.rwExitNotice.clear();
			}
			g_roomWatchExitPendingAtomic.store(true, std::memory_order_release);
		}

		void DrainRoomWatchChunksLocked()
		{
			if (!IsRoomWatchLocked() || g_sp.activeQueueIndex >= g_sp.rwGames.size())
				return;
			auto& buf = g_sp.rwGames[g_sp.activeQueueIndex];
			size_t fedBytes = 0u;
			while (!buf.chunks.empty() && fedBytes < 512u * 1024u)
			{
				std::vector<uint8_t> chunk = std::move(buf.chunks.front());
				buf.chunks.pop_front();
				const size_t sz = chunk.size();
				buf.bufferedBytes = (buf.bufferedBytes >= sz) ? (buf.bufferedBytes - sz) : 0u;
				if (sz == 0u)
					continue;
				g_sp.rwBytesFed += sz;
				fedBytes += sz;
				std::string err;
				(void)g_sp.client.feed_bytes(chunk.data(), sz, &err);
				if (!err.empty())
				{
					g_sp.rwFatalError = true;
					g_sp.rwErrorMessage = err;
					g_sp.statusDirty = true;
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
					cemuLog_log(LogType::Force, "[Smash4Spectate] RoomWatch stream decode error: {}", err);
#endif
					break;
				}
			}
		}

		void TailActiveSm4LiveLocked();

		void TailOrDrainActiveStreamLocked()
		{
			if (IsRoomWatchLocked())
				DrainRoomWatchChunksLocked();
			else
				TailActiveSm4LiveLocked();
		}

		const char* ComputeStatusStateStringLocked() noexcept
		{
			const auto st = g_sp.client.status();
			SpectateStatusInputs in{};
			in.exitRequested = g_sp.exitRequested;
			in.matchLaunchedForCurrentFile = g_sp.matchLaunchedForCurrentFile;
			in.baseSnapshotReady = g_sp.baseSnapshotReady;
			in.headerArmed = st.header_armed;
			in.curCut = IsCurrentQueueEntryCutLocked();
			in.hasNextQueued = (g_sp.activeQueueIndex + 1u) < ActiveQueueCountLocked();
			in.streamOver = IsStreamOverLocked();
			in.autoPlay = !IsRoomWatchLocked() && g_sp.comm.autoPlay;
			in.closeOnEnd = !IsRoomWatchLocked() && g_sp.comm.closeOnEnd;
			in.forceCatchUp = g_sp.forceCatchUp && !g_sp.userDroppedCatchUp;
			in.userDroppedCatchUp = g_sp.userDroppedCatchUp;
			in.holdEndedFrame = !IsRoomWatchLocked() && (g_sp.comm.closeOnEnd || g_sp.comm.autoPlay) && !g_sp.endCountdown.expired;
			in.dlcStageStandby = g_sp.dlcStageStandby;
			in.dlcStageColdBlocked = g_sp.dlcStageColdBlocked;
			in.clientPhase = st.phase;
			in.bufferedAheadFrames = st.buffered_ahead_frames;
			return ComputeSpectateStatusState(in);
		}

		void UpdateOverlaySnapshotLocked(const smash4_online::SpectateLiveEdgeDecision& dec)
		{
			const uint64_t nowMs = SteadyNowMs();
			const auto st = g_sp.client.status();
			const bool isRw = IsRoomWatchLocked();
			const bool curCut = IsCurrentQueueEntryCutLocked();
			const bool hasNextQueued = (g_sp.activeQueueIndex + 1u) < ActiveQueueCountLocked();
			const bool streamOverNow = IsStreamOverLocked();
			const bool drainingCutFile = g_sp.matchLaunchedForCurrentFile && curCut && st.buffered_ahead_frames > 0u;
			const bool gameFinished = IsCurrentSpectateGameFinished(
				g_sp.matchLaunchedForCurrentFile,
				st.phase,
				curCut,
				st.buffered_ahead_frames,
				g_sp.baseSnapshotReady,
				st.header_armed,
				streamOverNow,
				hasNextQueued);
			const bool effectiveCatchingUp =
				!g_sp.userDroppedCatchUp && (dec.fast_forward_catchup || g_sp.forceCatchUp);

			g_sp.overlay.active = g_sp.enabled;
			g_sp.overlay.isRoomWatch = isRw;
			g_sp.overlay.roomCode = isRw ? g_sp.roomWatchCode : std::string{};
			g_sp.overlay.currentFrame = st.cursor_frame;
			g_sp.overlay.liveEdgeFrame = st.buffered_frames;
			g_sp.overlay.gameNumber = (st.game_number > 0u) ? st.game_number : g_sp.activeGameNumber;
			g_sp.overlay.viewers = isRw ? 0u : std::max(g_sp.chat.viewers, g_sp.chat.spectatorsListCount);
			g_sp.overlay.liveLagSeconds = dec.live_lag_seconds;
			g_sp.overlay.catchingUp = effectiveCatchingUp;
			g_sp.overlay.userDroppedCatchUp = g_sp.userDroppedCatchUp;
			g_sp.overlay.muteAudio = ((dec.mute_audio && !drainingCutFile && !g_sp.userDroppedCatchUp) ||
			                          (g_sp.forceCatchUp && !g_sp.userDroppedCatchUp));
			g_sp.overlay.presentStride = effectiveCatchingUp
				? std::max<uint32_t>(
					1u,
					dec.fast_forward_catchup
						? dec.present_stride
						: smash4_online::kSpectateCatchupPresentStride)
				: 1u;
			g_sp.overlay.closeOnEnd = !isRw && g_sp.comm.closeOnEnd;
			g_sp.overlay.dlcStageStandby = g_sp.dlcStageStandby;
			g_sp.overlay.dlcStandbyStageId = g_sp.dlcStandbyStageId;
			g_sp.overlay.banner = isRw ? std::string{} : g_sp.comm.banner;
			g_sp.overlay.errorMessage = !g_sp.rwErrorMessage.empty()
				? g_sp.rwErrorMessage
				: (!g_sp.dlcColdBlockError.empty() ? g_sp.dlcColdBlockError : st.error_message);

			const bool wasBehindLive = (g_sp.overlay.phase == UiPillPhase::kBehindLive);
			if (g_sp.dlcStageColdBlocked || g_sp.rwFatalError || st.phase == smash4_online::SpectatePlaybackPhase::kError)
			{
				g_sp.overlay.phase = UiPillPhase::kError;
				if (g_sp.dlcStageColdBlocked)
					g_sp.overlay.muteAudio = true;
			}
			else if (g_sp.dlcStageStandby)
			{
				g_sp.overlay.muteAudio = !isRw || g_sp.rwHasLeftCss;
				g_sp.overlay.phase = (streamOverNow && !hasNextQueued)
					? UiPillPhase::kEnded
					: UiPillPhase::kDlcStageStandby;
			}
			else if (gameFinished)
			{
				g_sp.overlay.phase = (streamOverNow && !hasNextQueued)
					? UiPillPhase::kEnded
					: UiPillPhase::kBetweenGames;
			}
			else if (!g_sp.matchLaunchedForCurrentFile)
			{
				g_sp.overlay.phase = UiPillPhase::kLoading;
			}
			else if (!drainingCutFile &&
			         (dec.phase == smash4_online::SpectatePlaybackPhase::kBufferingInitial ||
			          dec.phase == smash4_online::SpectatePlaybackPhase::kUnderrunBuffering ||
			          dec.phase == smash4_online::SpectatePlaybackPhase::kWaitingForStream))
			{
				g_sp.overlay.phase = UiPillPhase::kBuffering;
			}
			else if (ShouldShowBehindLivePill(
			             effectiveCatchingUp,
			             g_sp.userDroppedCatchUp,
			             st.buffered_ahead_frames,
			             wasBehindLive))
			{
				g_sp.overlay.phase = UiPillPhase::kBehindLive;
			}
			else
			{
				g_sp.overlay.phase = UiPillPhase::kLive;
			}

			// 1. 5-second cancellable end countdown (standalone --spectate closeOnEnd/autoPlay only).
			const bool countdownEligible =
				!isRw &&
				(gameFinished || g_sp.dlcStageStandby) && streamOverNow && !hasNextQueued &&
				(g_sp.comm.closeOnEnd || g_sp.comm.autoPlay) && !g_sp.exitRequested;
			const bool wasExpired = g_sp.endCountdown.expired;
			const bool expiredNow = AdvanceEndCountdown(g_sp.endCountdown, countdownEligible, !isRw && g_sp.comm.autoPlay, nowMs);
			if (expiredNow && !wasExpired)
				g_sp.statusDirty = true;
			g_sp.overlay.endCountdownActive = g_sp.endCountdown.active;
			g_sp.overlay.endCountdownAutoPlay = g_sp.endCountdown.autoPlay;
			g_sp.overlay.endCountdownSecondsLeft = g_sp.endCountdown.secondsLeft;
			g_sp.overlay.endCountdownProgress = g_sp.endCountdown.progress;

			// 2. 15-second busy-connection explainer while waiting on player stream data
			//    (excludes cold boot before BaseSnapshot and local load after S4SH arrives;
			//    resets whenever new stream bytes or frames arrive while buffering).
			const bool isWaitingForData = ShouldCountWaitingForBusyExplainer(
				gameFinished,
				curCut,
				streamOverNow,
				g_sp.baseSnapshotReady,
				g_sp.matchLaunchedForCurrentFile,
				st.header_armed,
				g_sp.overlay.phase);
			UpdateWaitingExplainer(
				g_sp.waitingExplainer,
				isWaitingForData,
				nowMs,
				isRw ? g_sp.rwBytesFed : g_sp.activeFileOffset,
				st.buffered_frames);
			g_sp.overlay.showBusyConnectionExplainer = g_sp.waitingExplainer.showBusyExplainer;
			g_sp.overlay.waitingSeconds = g_sp.waitingExplainer.waitingSeconds;

			// 3. Catch-up progress %, ETA, and <1.5x slow warning.
			UpdateCatchupProgress(
				g_sp.catchupProgress,
				effectiveCatchingUp,
				st.cursor_frame,
				st.buffered_frames,
				smash4_online::kSpectateDefaultLiveBufferFrames,
				st.game_ended,
				nowMs);
			g_sp.overlay.catchupPercent = g_sp.catchupProgress.percent;
			g_sp.overlay.catchupEtaSeconds = g_sp.catchupProgress.etaSeconds;
			g_sp.overlay.catchupSlow = g_sp.catchupProgress.slow;

			g_muteAudioCatchupAtomic.store(g_sp.overlay.muteAudio, std::memory_order_release);
		}

		void WriteStatusJsonLocked(bool force)
		{
			if (!g_sp.enabled || g_sp.comm.statusPath.empty())
				return;
			const uint64_t nowMs = SteadyNowMs();
			const char* stateStr = ComputeStatusStateStringLocked();
			if (!force && !g_sp.statusDirty &&
			    g_sp.lastWrittenStatusState == stateStr &&
			    nowMs >= g_sp.lastStatusWriteMs &&
			    (nowMs - g_sp.lastStatusWriteMs) < kStatusWriteIntervalMs)
			{
				return;
			}

			const auto st = g_sp.client.status();
			picojson::object o;
			if (!g_sp.comm.commandId.empty())
				o["commandId"] = picojson::value(g_sp.comm.commandId);
			o["run"] = picojson::value(g_sp.runId);
			o["state"] = picojson::value(std::string(stateStr));
			if (!g_sp.activeFilePath.empty())
				o["replay"] = picojson::value(g_sp.activeFilePath);
			o["frame"] = picojson::value(static_cast<double>(st.cursor_frame));
			o["currentFrame"] = picojson::value(static_cast<double>(st.cursor_frame));
			o["liveEdgeFrame"] = picojson::value(static_cast<double>(st.buffered_frames));
			o["last_frame"] = picojson::value(static_cast<double>(st.buffered_frames));
			o["index"] = picojson::value(static_cast<double>(g_sp.activeQueueIndex));
			o["count"] = picojson::value(static_cast<double>(g_sp.comm.queue.size()));
			o["game"] = picojson::value(static_cast<double>((st.game_number > 0u) ? st.game_number : g_sp.activeGameNumber));
			o["viewers"] = picojson::value(static_cast<double>(std::max(g_sp.chat.viewers, g_sp.chat.spectatorsListCount)));
			o["closeOnEnd"] = picojson::value(g_sp.comm.closeOnEnd);
			const std::string& effectiveErr = !g_sp.dlcColdBlockError.empty() ? g_sp.dlcColdBlockError : st.error_message;
			if (!effectiveErr.empty())
				o["error"] = picojson::value(effectiveErr);

			if (!g_sp.chatOutbox.empty())
			{
				picojson::object chatObj;
				chatObj["run"] = picojson::value(g_sp.runId);
				picojson::array outArr;
				for (const auto& item : g_sp.chatOutbox)
				{
					picojson::object io;
					io["seq"] = picojson::value(static_cast<double>(item.seq));
					io["stream"] = picojson::value(item.stream);
					switch (item.kind)
					{
					case ChatOutboxEntry::Kind::kSend:
						io["send"] = picojson::value(item.text);
						break;
					case ChatOutboxEntry::Kind::kHide:
						io["hide"] = picojson::value(item.targetUid);
						io["hidden"] = picojson::value(item.hidden);
						break;
					case ChatOutboxEntry::Kind::kReport:
						io["report"] = picojson::value(static_cast<double>(item.reportLineId));
						break;
					case ChatOutboxEntry::Kind::kList:
						io["list"] = picojson::value(std::string(item.listNext ? "next" : "first"));
						break;
					}
					outArr.emplace_back(std::move(io));
				}
				chatObj["out"] = picojson::value(std::move(outArr));
				o["chat"] = picojson::value(std::move(chatObj));
			}

			if (g_sp.multiviewRequestSeq > 0u && !g_sp.multiviewRequestAction.empty())
			{
				picojson::object mvObj;
				mvObj["seq"] = picojson::value(static_cast<double>(g_sp.multiviewRequestSeq));
				mvObj["action"] = picojson::value(g_sp.multiviewRequestAction);
				o["multiviewRequest"] = picojson::value(std::move(mvObj));
			}

			const std::string serialized = picojson::value(std::move(o)).serialize();
			if (WriteFileAtomic(fs::path(g_sp.comm.statusPath), serialized))
			{
				g_sp.lastStatusWriteMs = nowMs;
				g_sp.lastWrittenStatusState = stateStr;
				g_sp.statusDirty = false;
			}
		}

		void ResetClientForFileLocked(const std::string& filePath, size_t queueIdx, uint32_t gameNum)
		{
			g_sp.activeQueueIndex = queueIdx;
			g_sp.activeFilePath = filePath;
			g_sp.activeFileOffset = 0u;
			g_sp.activeGameNumber = std::max<uint32_t>(1u, gameNum);
			g_sp.matchLaunchedForCurrentFile = false;
			g_sp.matchSimStarted = false;
			g_sp.dlcStageStandby = false;
			g_sp.dlcStageColdBlocked = false;
			g_sp.dlcStandbyStageId = 0u;
			g_sp.dlcColdBlockError.clear();
			g_sp.forceCatchUp = false;
			g_sp.userDroppedCatchUp = false;
			g_sp.overlay.phase = UiPillPhase::kLoading;
			g_sp.overlay.catchingUp = false;
			g_sp.overlay.userDroppedCatchUp = false;
			g_sp.endCountdown = {};
			g_sp.waitingExplainer = {};
			g_sp.catchupProgress = {};
			g_sp.hasActiveStep = false;
			g_sp.activeFrameIndex = -1;
			g_sp.lastVerifiedCrcFrame = -1;
			g_sp.desyncLoggedForCurrentGame = false;
			g_sp.activeStageId = 0u;
			g_sp.activeStageForm = 0u;
			g_sp.activeHandicapPct = 0u;
			g_sp.activeHandicapIdxs.fill(0u);
			g_sp.activePortsMask = 0u;
			g_sp.activeGcMask = 0u;
			g_sp.activeGcPads.fill(GameCube::PadStatus::Neutral());
			g_sp.catchupFrameCounter = 0u;
			g_sp.wasBuffering = false;
			g_sp.wasFastForward = false;
			g_sp.lastPacing = {};

			auto jcfg = smash4_online::SpectateJitterConfig::from_target_buffer(
				smash4_online::kSpectateDefaultLiveBufferFrames);
			jcfg.catchup_present_stride = smash4_online::kSpectateCatchupPresentStride;
			g_sp.client.configure(jcfg);
			g_sp.client.set_expected_manifest({}, false);
			g_sp.client.start();
			g_sp.statusDirty = true;

			g_activeMatchPlaybackAtomic.store(false, std::memory_order_release);
			g_muteAudioCatchupAtomic.store(false, std::memory_order_release);
			g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
		}

		// Returns true when comm.json changed target stream/game immediately (requiring BaseSnapshot reset).
		bool PollCommJsonLocked(bool force, bool& outNeedDisengage)
		{
			outNeedDisengage = false;
			const uint64_t nowMs = SteadyNowMs();
			if (!force && nowMs >= g_sp.lastCommPollMs && (nowMs - g_sp.lastCommPollMs) < kCommPollIntervalMs)
				return false;
			g_sp.lastCommPollMs = nowMs;

			std::string raw;
			if (!ReadFileBounded(g_sp.commPath, kMaxSmallJsonBytes, raw))
				return false;
			const uint64_t h = Fnv1a64(raw);
			if (g_sp.hasComm && h == g_sp.lastCommHash)
				return false;

			CommConfig next{};
			if (!ParseCommJson(raw, g_sp.commPath, next))
				return false;

			const bool firstLoad = !g_sp.hasComm;
			const bool commandChanged = !firstLoad && !next.commandId.empty() && next.commandId != g_sp.comm.commandId;
			const bool flatGameIncremented = !firstLoad && next.explicitGame > 0u && next.explicitGame != g_sp.comm.explicitGame;
			const std::string nextPrimaryPath = next.queue.empty() ? std::string{} : next.queue.front().path;
			const bool flatFileChanged = !firstLoad && next.queue.size() == 1u && !nextPrimaryPath.empty() &&
			                             nextPrimaryPath != g_sp.activeFilePath && next.commandId == g_sp.comm.commandId;

			g_sp.comm = std::move(next);
			g_sp.hasComm = true;
			g_sp.lastCommHash = h;
			g_sp.statusDirty = true;

			if (firstLoad || commandChanged || flatGameIncremented || flatFileChanged)
			{
				if (firstLoad || commandChanged)
					g_sp.hasLaunchedAnyBaseGame = false;
				const uint32_t targetGame = (g_sp.comm.explicitGame > 0u) ? g_sp.comm.explicitGame : 1u;
				if (!g_sp.comm.queue.empty())
				{
					const bool wasRunning = g_sp.matchLaunchedForCurrentFile;
					ResetClientForFileLocked(g_sp.comm.queue[0].path, 0u, targetGame);
					if (wasRunning)
						outNeedDisengage = true;
					return true;
				}
			}
			return false;
		}

		void TailActiveSm4LiveLocked()
		{
			if (g_sp.activeFilePath.empty())
				return;
			std::ifstream f(fs::path(g_sp.activeFilePath), std::ios::binary);
			if (!f.is_open())
				return;
			f.seekg(0, std::ios::end);
			const std::streamoff endPos = f.tellg();
			if (endPos <= 0 || static_cast<uint64_t>(endPos) <= g_sp.activeFileOffset)
				return;

			f.seekg(static_cast<std::streamoff>(g_sp.activeFileOffset), std::ios::beg);
			std::vector<uint8_t> buf(kTailReadChunkBytes);
			size_t totalRead = 0u;
			while (totalRead < 512u * 1024u)
			{
				f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
				const auto got = static_cast<size_t>(std::max<std::streamsize>(0, f.gcount()));
				if (got == 0u)
					break;
				g_sp.activeFileOffset += got;
				totalRead += got;
				std::string err;
				(void)g_sp.client.feed_bytes(buf.data(), got, &err);
				if (!err.empty())
				{
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
					cemuLog_log(LogType::Force, "[Smash4Spectate] Stream decode error on '{}': {}", g_sp.activeFilePath, err);
#endif
					g_sp.statusDirty = true;
					break;
				}
			}
		}

		void PollChatFilesLocked(bool force)
		{
			if (!g_sp.hasComm)
				return;
			const uint64_t nowMs = SteadyNowMs();
			if (!force && nowMs >= g_sp.lastChatPollMs && (nowMs - g_sp.lastChatPollMs) < kChatPollIntervalMs)
				return;
			g_sp.lastChatPollMs = nowMs;

			if (!g_sp.comm.chatPath.empty())
			{
				std::string raw;
				if (ReadFileBounded(fs::path(g_sp.comm.chatPath), kMaxSmallJsonBytes, raw))
				{
					const uint64_t h = Fnv1a64(raw);
					if (h != g_sp.lastChatFileHash)
					{
						g_sp.lastChatFileHash = h;
						std::string doneRun;
						uint64_t doneSeq = 0u;
						if (ParseSpectatorChatJson(raw, g_sp.chat, &doneRun, &doneSeq))
						{
							g_sp.chat.lastMessageMs = nowMs;
							if (!doneRun.empty() && doneRun == g_sp.runId && doneSeq > 0u)
							{
								const size_t before = g_sp.chatOutbox.size();
								g_sp.chatOutbox.erase(
									std::remove_if(g_sp.chatOutbox.begin(), g_sp.chatOutbox.end(),
									               [doneSeq](const ChatOutboxEntry& e) { return e.seq <= doneSeq; }),
									g_sp.chatOutbox.end());
								if (g_sp.chatOutbox.size() != before)
									g_sp.statusDirty = true;
							}
						}
					}
				}
				else if (g_sp.chat.active)
				{
					g_sp.chat.active = false;
					g_sp.lastChatFileHash = 0u;
				}
			}

			if (!g_sp.comm.spectatorsPath.empty())
			{
				std::string raw;
				if (ReadFileBounded(fs::path(g_sp.comm.spectatorsPath), kMaxSmallJsonBytes, raw))
				{
					const uint64_t h = Fnv1a64(raw);
					if (h != g_sp.lastSpecListFileHash)
					{
						g_sp.lastSpecListFileHash = h;
						(void)ParseSpectatorListJson(raw, g_sp.chat);
					}
				}
			}
		}

		bool AdvanceToNextQueuedGameIfReadyLocked(bool& outNeedDisengage)
		{
			outNeedDisengage = false;
			if (IsRoomWatchLocked())
			{
				if ((g_sp.activeQueueIndex + 1u) >= g_sp.rwGames.size())
					return false;
				const auto st = g_sp.client.status();
				const bool curCut = g_sp.rwGames[g_sp.activeQueueIndex].cut;
				const bool finishedCurrent =
					g_sp.dlcStageStandby ||
					IsCurrentSpectateGameFinished(
						g_sp.matchLaunchedForCurrentFile,
						st.phase,
						curCut,
						st.buffered_ahead_frames,
						g_sp.baseSnapshotReady,
						st.header_armed,
						g_sp.rwStreamOver,
						/*hasNextQueued=*/true) ||
					(st.phase == smash4_online::SpectatePlaybackPhase::kError);
				if (!finishedCurrent)
					return false;
				const size_t nextIdx = g_sp.activeQueueIndex + 1u;
				const uint32_t nextGame = std::max<uint32_t>(g_sp.activeGameNumber + 1u, g_sp.rwGames[nextIdx].gameNumber);
				const bool wasRunning = g_sp.matchLaunchedForCurrentFile;
				ResetClientForFileLocked({}, nextIdx, nextGame);
				if (wasRunning)
					outNeedDisengage = true;
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
				cemuLog_log(LogType::Force, "[Smash4Spectate] RoomWatch seamless set transition -> game {} (no process restart)",
					nextGame);
#endif
				return true;
			}
			if (!g_sp.hasComm || (g_sp.activeQueueIndex + 1u) >= g_sp.comm.queue.size())
				return false;
			const auto st = g_sp.client.status();
			const bool curCut = g_sp.comm.queue[g_sp.activeQueueIndex].cut;
			const bool finishedCurrent =
				g_sp.dlcStageStandby ||
				IsCurrentSpectateGameFinished(
					g_sp.matchLaunchedForCurrentFile,
					st.phase,
					curCut,
					st.buffered_ahead_frames,
					g_sp.baseSnapshotReady,
					st.header_armed,
					g_sp.comm.streamOver,
					/*hasNextQueued=*/true) ||
				(st.phase == smash4_online::SpectatePlaybackPhase::kError);
			if (!finishedCurrent)
				return false;

			const size_t nextIdx = g_sp.activeQueueIndex + 1u;
			const uint32_t nextGame = g_sp.activeGameNumber + 1u;
			const bool wasRunning = g_sp.matchLaunchedForCurrentFile;
			ResetClientForFileLocked(g_sp.comm.queue[nextIdx].path, nextIdx, nextGame);
			if (wasRunning)
				outNeedDisengage = true;
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
			cemuLog_log(LogType::Force, "[Smash4Spectate] Seamless set transition -> queue[{}] '{}' (no process restart)",
				nextIdx, g_sp.activeFilePath);
#endif
			return true;
		}
		void StepPlaybackFrameLocked(std::unique_lock<std::mutex>& lk,
		                             bool allowBufferWait,
		                             bool& inOutNeedDisengage,
		                             smash4_online::SpectateLiveEdgeDecision& outDec)
		{
			outDec = g_sp.client.evaluate_live_edge();
			bool didBufferWait = false;
			if (allowBufferWait)
			{
				// Hold cleanly on initial buffer or underrun without advancing guest simulation frames
				// until frames arrive, the current file is marked cut (no more bytes will arrive),
				// a new game queues, the stream ends, Exit is clicked, or shutdown starts.
				while (outDec.hold_playback &&
				       (outDec.phase == smash4_online::SpectatePlaybackPhase::kBufferingInitial ||
				        outDec.phase == smash4_online::SpectatePlaybackPhase::kUnderrunBuffering) &&
				       g_sp.enabled &&
				       !inOutNeedDisengage &&
				       !g_sp.exitRequested &&
				       !g_sp.rwExitPending &&
				       !g_sp.closeTriggered &&
				       !g_shutdownRequestedAtomic.load(std::memory_order_acquire))
				{
					const bool curCutNow = IsCurrentQueueEntryCutLocked();
					const bool hasNext = (g_sp.activeQueueIndex + 1u) < ActiveQueueCountLocked();
					if (curCutNow || (IsStreamOverLocked() && !hasNext) || g_sp.rwFatalError ||
					    (IsRoomWatchLocked() && !g_sp.rwInRoom))
						break;
					didBufferWait = true;
					ApplyHostAudioMuteLocked(true, /*isBuffering=*/true, /*fastForwardCatchup=*/false, /*gameFinished=*/false);
					g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
					UpdateOverlaySnapshotLocked(outDec);
					WriteStatusJsonLocked(true);
					if (const auto repaintCb = g_bufferingRepaintCb.load(std::memory_order_acquire))
						repaintCb();
					g_sp.bufferWaitCv.wait_for(lk, std::chrono::milliseconds(16), []() {
						return !g_sp.enabled || g_sp.exitRequested || g_sp.rwExitPending || g_sp.closeTriggered ||
						       g_sp.rwFatalError || g_sp.rwStreamOver ||
						       (IsRoomWatchLocked() && (!g_sp.rwInRoom || !g_sp.rwAnyPeerInGame)) ||
						       (IsRoomWatchLocked() && g_sp.activeQueueIndex < g_sp.rwGames.size() &&
						        !g_sp.rwGames[g_sp.activeQueueIndex].chunks.empty()) ||
						       g_shutdownRequestedAtomic.load(std::memory_order_acquire);
					});
					PumpRoomWatchStateUnlocked(lk);
					if (!g_sp.enabled || g_sp.exitRequested || g_sp.rwExitPending || g_sp.closeTriggered ||
					    g_sp.rwFatalError || (IsRoomWatchLocked() && !g_sp.rwInRoom) ||
					    g_shutdownRequestedAtomic.load(std::memory_order_acquire))
						break;
					if (IsRoomWatchLocked() && !g_sp.rwAnyPeerInGame)
					{
						if (g_sp.activeQueueIndex < g_sp.rwGames.size())
							g_sp.rwGames[g_sp.activeQueueIndex].cut = true;
						EvaluateAndArmRoomWatchExitLocked();
						break;
					}
					if (!IsRoomWatchLocked())
					{
						bool dummyD = false;
						(void)PollCommJsonLocked(true, dummyD);
						if (dummyD)
						{
							inOutNeedDisengage = true;
							break;
						}
					}
					TailOrDrainActiveStreamLocked();
					if (!IsRoomWatchLocked())
						PollChatFilesLocked(false);
					bool nextD = false;
					if (AdvanceToNextQueuedGameIfReadyLocked(nextD))
					{
						if (nextD)
							inOutNeedDisengage = true;
						break;
					}
					outDec = g_sp.client.evaluate_live_edge();
				}

				// Hold/freeze the final frame cleanly on normal kGameEnded OR mid-match cut
				// (curCut && buffered == 0) while no next game is queued, so guest simulation
				// neither drops to CSS during the 5s end countdown nor advances with stale inputs!
				auto shouldFreezeFinalFrameNow = [&]() -> bool {
					const auto stNow = g_sp.client.status();
					const bool curCutNow = IsCurrentQueueEntryCutLocked();
					const bool hasNext = (g_sp.activeQueueIndex + 1u) < ActiveQueueCountLocked();
					const bool streamOverNow = IsStreamOverLocked();
					const bool finishedNow = IsCurrentSpectateGameFinished(
						g_sp.matchLaunchedForCurrentFile,
						stNow.phase,
						curCutNow,
						stNow.buffered_ahead_frames,
						g_sp.baseSnapshotReady,
						stNow.header_armed,
						streamOverNow,
						hasNext);
					if (IsRoomWatchLocked())
					{
						// In RoomWatch: release immediately to ExitRoomWatchToCss once stream ends
						// or room returns to lobby/kicks us; hold ONLY between Bo3 games while active!
						if (!finishedNow || hasNext || g_sp.exitRequested || g_sp.rwExitPending ||
						    g_sp.rwFatalError || streamOverNow || !g_sp.rwInRoom || !g_sp.rwAnyPeerInGame ||
						    g_shutdownRequestedAtomic.load(std::memory_order_acquire))
							return false;
						return true;
					}
					return ShouldFreezeGuestSimAtGameEnd(
						finishedNow,
						hasNext,
						g_sp.exitRequested,
						g_sp.closeTriggered,
						g_shutdownRequestedAtomic.load(std::memory_order_acquire),
						g_sp.comm.streamOver,
						g_sp.comm.closeOnEnd,
						g_sp.comm.autoPlay,
						g_sp.endCountdown.expired);
				};

				while (g_sp.enabled && !inOutNeedDisengage && shouldFreezeFinalFrameNow())
				{
					didBufferWait = true;
					ApplyHostAudioMuteLocked(true, /*isBuffering=*/false, /*fastForwardCatchup=*/false, /*gameFinished=*/true);
					g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
					UpdateOverlaySnapshotLocked(outDec);
					WriteStatusJsonLocked(g_sp.statusDirty);
					if (!shouldFreezeFinalFrameNow())
						break;
					if (const auto repaintCb = g_bufferingRepaintCb.load(std::memory_order_acquire))
						repaintCb();
					const bool cancelledBeforeWait = g_sp.endCountdown.cancelled;
					g_sp.bufferWaitCv.wait_for(lk, std::chrono::milliseconds(16), [&]() {
						return !g_sp.enabled || g_sp.exitRequested || g_sp.rwExitPending || g_sp.closeTriggered ||
						       g_sp.rwStreamOver || g_sp.rwFatalError ||
						       (IsRoomWatchLocked() && (!g_sp.rwInRoom || !g_sp.rwAnyPeerInGame ||
						                                (g_sp.activeQueueIndex + 1u) < g_sp.rwGames.size())) ||
						       g_shutdownRequestedAtomic.load(std::memory_order_acquire) ||
						       g_sp.endCountdown.cancelled != cancelledBeforeWait;
					});
					PumpRoomWatchStateUnlocked(lk);
					if (!g_sp.enabled || g_sp.exitRequested || g_sp.rwExitPending || g_sp.closeTriggered ||
					    g_sp.rwFatalError ||
					    (IsRoomWatchLocked() && (!g_sp.rwInRoom || !g_sp.rwAnyPeerInGame)) ||
					    g_shutdownRequestedAtomic.load(std::memory_order_acquire))
					{
						if (IsRoomWatchLocked())
							EvaluateAndArmRoomWatchExitLocked();
						break;
					}
					if (!IsRoomWatchLocked())
					{
						bool dummyD = false;
						(void)PollCommJsonLocked(true, dummyD);
						if (dummyD)
						{
							inOutNeedDisengage = true;
							break;
						}
					}
					TailOrDrainActiveStreamLocked();
					if (!IsRoomWatchLocked())
						PollChatFilesLocked(false);
					bool nextD = false;
					if (AdvanceToNextQueuedGameIfReadyLocked(nextD))
					{
						if (nextD)
							inOutNeedDisengage = true;
						break;
					}
					outDec = g_sp.client.evaluate_live_edge();
				}
			}

			const bool curCutNow = IsCurrentQueueEntryCutLocked();
			const bool drainingCutFile = curCutNow && outDec.hold_playback && outDec.buffered_ahead_frames > 0u;
			const bool isBufferingNow = outDec.hold_playback && !drainingCutFile;

			if (g_sp.userDroppedCatchUp &&
			    outDec.buffered_ahead_frames <= smash4_online::kSpectateDefaultLiveBufferFrames)
			{
				g_sp.userDroppedCatchUp = false;
			}

			if (g_sp.forceCatchUp &&
			    (isBufferingNow || outDec.buffered_ahead_frames <= smash4_online::kSpectateDefaultLiveBufferFrames))
			{
				g_sp.forceCatchUp = false;
			}

			const bool fastForward = !isBufferingNow && !g_sp.userDroppedCatchUp && (outDec.fast_forward_catchup || g_sp.forceCatchUp);
			const float paceSpeed = (g_sp.userDroppedCatchUp || curCutNow) ? 1.0f : outDec.target_speed;
			bool skipPresentNow = false;
			if (fastForward)
			{
				ApplyHostAudioMuteLocked(true, /*isBuffering=*/false, /*fastForwardCatchup=*/true, /*gameFinished=*/false);
				++g_sp.catchupFrameCounter;
				const uint32_t stride = std::max<uint32_t>(
					1u,
					outDec.fast_forward_catchup
						? outDec.present_stride
						: smash4_online::kSpectateCatchupPresentStride);
				skipPresentNow = (g_sp.catchupFrameCounter % stride) != 0u;
				g_skipPresentCatchupAtomic.store(skipPresentNow, std::memory_order_release);
			}
			else
			{
				const auto stStep = g_sp.client.status();
				const bool hasNextStep = (g_sp.activeQueueIndex + 1u) < ActiveQueueCountLocked();
				const bool gameFinishedStep = IsCurrentSpectateGameFinished(
					g_sp.matchLaunchedForCurrentFile,
					stStep.phase,
					curCutNow,
					stStep.buffered_ahead_frames,
					g_sp.baseSnapshotReady,
					stStep.header_armed,
					IsStreamOverLocked(),
					hasNextStep);
				const bool muteForBuffering = isBufferingNow &&
					(outDec.phase == smash4_online::SpectatePlaybackPhase::kBufferingInitial ||
					 outDec.phase == smash4_online::SpectatePlaybackPhase::kUnderrunBuffering);
				ApplyHostAudioMuteLocked(
					ShouldMuteHostAudioForSpectateState(
						g_sp.enabled,
						g_sp.baseSnapshotReady,
						g_sp.matchLaunchedForCurrentFile,
						g_sp.matchSimStarted,
						gameFinishedStep,
						muteForBuffering,
						/*fastForwardCatchup=*/false),
					muteForBuffering,
					/*fastForwardCatchup=*/false,
					gameFinishedStep);
				g_sp.catchupFrameCounter = 0u;
				skipPresentNow = false;
				g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
			}

			const bool resetPacer = didBufferWait ||
			                        (g_sp.wasBuffering && !isBufferingNow) ||
			                        (g_sp.wasFastForward != fastForward);
			g_sp.wasBuffering = isBufferingNow;
			g_sp.wasFastForward = fastForward;
			g_sp.lastPacing.targetSpeed = paceSpeed;
			g_sp.lastPacing.fastForward = fastForward;
			g_sp.lastPacing.skipPresent = skipPresentNow;
			g_sp.lastPacing.resetPacer = resetPacer;
			++g_sp.lastPacing.updateCount;
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
			Rollback::SetSpectatePlaybackPacing(paceSpeed, fastForward, skipPresentNow, resetPacer);
#endif

			smash4_online::ReplayCursorStep step{};
			if (!inOutNeedDisengage)
			{
				if (!outDec.hold_playback && g_sp.client.step_playback_frame(step))
				{
					ApplyDecodedReplayStepLocked(step);
				}
				else if (drainingCutFile && g_sp.client.cursor().next_frame(step))
				{
					// File is permanently cut (no further chunks or S4SE will arrive) with fewer
					// buffered frames than the live-edge target: drain remaining frames cleanly.
					ApplyDecodedReplayStepLocked(step);
				}
			}
		}

		bool VerifyCompletedFrameCrcLocked(uint32_t localGameplayCrc,
		                                   bool* outMatched = nullptr,
		                                   bool* outLoggedDesync = nullptr)
		{
			if (outMatched)
				*outMatched = true;
			if (outLoggedDesync)
				*outLoggedDesync = false;
			if (!g_sp.hasActiveStep || g_sp.activeFrameIndex < 0 ||
			    g_sp.activeFrameIndex == g_sp.lastVerifiedCrcFrame)
				return false;
			const int32_t doneFrame = g_sp.activeFrameIndex;
			if (!g_sp.client.has_expected_crc(doneFrame))
				return false;
			uint32_t expectedCrc = 0u;
			(void)g_sp.client.peek_expected_crc(doneFrame, expectedCrc);
			g_sp.lastVerifiedCrcFrame = doneFrame;
			const bool matched = g_sp.client.verify_gameplay_crc(doneFrame, localGameplayCrc);
			if (outMatched)
				*outMatched = matched;
			if (!matched && !g_sp.desyncLoggedForCurrentGame)
			{
				g_sp.desyncLoggedForCurrentGame = true;
				if (outLoggedDesync)
					*outLoggedDesync = true;
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
				if ((g_sp.activePortsMask & 0xF0u) != 0u)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Spectate] DESYNC detected at frame={} game={} actual=0x{:08x} expected=0x{:08x} "
						"(stage={} form={} handicapPct={} handicapIdx=[{},{},{},{},{},{},{},{}])",
						doneFrame,
						static_cast<unsigned>(g_sp.activeGameNumber),
						localGameplayCrc,
						expectedCrc,
						static_cast<unsigned>(g_sp.activeStageId),
						static_cast<unsigned>(g_sp.activeStageForm),
						static_cast<unsigned>(g_sp.activeHandicapPct),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[0]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[1]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[2]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[3]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[4]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[5]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[6]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[7]));
				}
				else
				{
					cemuLog_log(LogType::Force,
						"[Smash4Spectate] DESYNC detected at frame={} game={} actual=0x{:08x} expected=0x{:08x} "
						"(stage={} form={} handicapPct={} handicapIdx=[{},{},{},{}])",
						doneFrame,
						static_cast<unsigned>(g_sp.activeGameNumber),
						localGameplayCrc,
						expectedCrc,
						static_cast<unsigned>(g_sp.activeStageId),
						static_cast<unsigned>(g_sp.activeStageForm),
						static_cast<unsigned>(g_sp.activeHandicapPct),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[0]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[1]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[2]),
						static_cast<unsigned>(g_sp.activeHandicapIdxs[3]));
				}
#endif
			}
			return true;
		}
	} // namespace

	bool AdvanceEndCountdown(EndCountdownState& st,
	                         bool eligible,
	                         bool autoPlay,
	                         uint64_t nowMs) noexcept
	{
		if (!eligible)
		{
			st = {};
			return false;
		}
		if (st.cancelled)
		{
			st.active = false;
			st.expired = false;
			st.secondsLeft = 0u;
			return false;
		}
		if (st.expired)
		{
			st.active = false;
			st.secondsLeft = 0u;
			st.progress = 1.0f;
			return true;
		}
		if (!st.active)
		{
			st.active = true;
			st.autoPlay = autoPlay;
			st.startedAtMs = nowMs;
			st.secondsLeft = 5u;
			st.progress = 0.0f;
			return false;
		}
		st.autoPlay = autoPlay;
		const uint64_t elapsedMs = (nowMs >= st.startedAtMs) ? (nowMs - st.startedAtMs) : 0u;
		if (elapsedMs >= kEndCountdownDurationMs)
		{
			st.active = false;
			st.expired = true;
			st.secondsLeft = 0u;
			st.progress = 1.0f;
			return true;
		}
		const uint64_t remMs = kEndCountdownDurationMs - elapsedMs;
		st.secondsLeft = std::clamp<uint32_t>(static_cast<uint32_t>((remMs + 999u) / 1000u), 1u, 5u);
		st.progress = std::clamp(static_cast<float>(elapsedMs) / static_cast<float>(kEndCountdownDurationMs), 0.0f, 1.0f);
		return false;
	}

	void CancelEndCountdownState(EndCountdownState& st) noexcept
	{
		st.active = false;
		st.cancelled = true;
		st.expired = false;
		st.secondsLeft = 0u;
	}

	bool ShouldCountWaitingForBusyExplainer(bool gameFinished,
	                                        bool curCut,
	                                        bool streamOver,
	                                        bool baseSnapshotReady,
	                                        bool matchLaunchedForCurrentFile,
	                                        bool headerArmed,
	                                        UiPillPhase phase) noexcept
	{
		if (gameFinished || curCut || streamOver || !baseSnapshotReady)
			return false;
		if (phase == UiPillPhase::kBuffering)
			return true;
		if (phase == UiPillPhase::kLoading && !matchLaunchedForCurrentFile && !headerArmed)
			return true;
		return false;
	}

	void UpdateWaitingExplainer(WaitingExplainerState& st,
	                            bool isWaitingForData,
	                            uint64_t nowMs,
	                            uint64_t observedBytes,
	                            uint32_t observedFrames) noexcept
	{
		if (!isWaitingForData)
		{
			st = {};
			return;
		}
		if (!st.waiting)
		{
			st.waiting = true;
			st.waitingSinceMs = nowMs;
			st.lastProgressBytes = observedBytes;
			st.lastProgressFrames = observedFrames;
			st.waitingSeconds = 0u;
			st.showBusyExplainer = false;
			return;
		}
		if (observedBytes > st.lastProgressBytes || observedFrames > st.lastProgressFrames)
		{
			st.waitingSinceMs = nowMs;
			st.lastProgressBytes = observedBytes;
			st.lastProgressFrames = observedFrames;
			st.waitingSeconds = 0u;
			st.showBusyExplainer = false;
			return;
		}
		const uint64_t elapsedMs = (nowMs >= st.waitingSinceMs) ? (nowMs - st.waitingSinceMs) : 0u;
		st.waitingSeconds = static_cast<uint32_t>(elapsedMs / 1000u);
		st.showBusyExplainer = (elapsedMs >= kBusyWaitExplainThresholdMs);
	}

	bool ShouldFreezeGuestSimAtGameEnd(bool gameFinished,
	                                   bool hasNextQueued,
	                                   bool exitRequested,
	                                   bool closeTriggered,
	                                   bool shutdownRequested,
	                                   bool streamOver,
	                                   bool closeOnEnd,
	                                   bool autoPlay,
	                                   bool endCountdownExpired) noexcept
	{
		if (!gameFinished || hasNextQueued || exitRequested || closeTriggered || shutdownRequested)
			return false;
		if (streamOver && closeOnEnd && !autoPlay && endCountdownExpired)
			return false;
		return true;
	}

	void UpdateCatchupProgress(CatchupProgressState& st,
	                           bool catchingUp,
	                           uint32_t currentFrame,
	                           uint32_t liveEdgeFrame,
	                           uint32_t targetBufferFrames,
	                           bool gameEnded,
	                           uint64_t nowMs) noexcept
	{
		if (!catchingUp)
		{
			st = {};
			return;
		}
		if (!st.active)
		{
			st.active = true;
			st.startFrame = currentFrame;
			st.startedAtMs = nowMs;
			st.lastSampleFrame = currentFrame;
			st.lastSampleMs = nowMs;
			st.measuredSpeedX = 0.0f;
			st.percent = 0u;
			st.etaSeconds = 0u;
			st.slow = false;
		}
		if (currentFrame < st.startFrame)
			st.startFrame = currentFrame;

		const uint32_t effectiveTargetBuffer = gameEnded ? 0u : targetBufferFrames;
		const uint32_t targetFrame = (liveEdgeFrame > effectiveTargetBuffer) ? (liveEdgeFrame - effectiveTargetBuffer) : liveEdgeFrame;
		const uint32_t span = (targetFrame > st.startFrame) ? (targetFrame - st.startFrame) : 1u;
		const uint32_t done = (currentFrame > st.startFrame) ? (currentFrame - st.startFrame) : 0u;
		st.percent = std::clamp<uint32_t>(
			static_cast<uint32_t>(std::lround(100.0 * static_cast<double>(done) / static_cast<double>(span))),
			0u,
			99u);

		if (nowMs > st.lastSampleMs && (nowMs - st.lastSampleMs) >= 250u)
		{
			const double dtSec = static_cast<double>(nowMs - st.lastSampleMs) / 1000.0;
			const uint32_t df = (currentFrame >= st.lastSampleFrame) ? (currentFrame - st.lastSampleFrame) : 0u;
			const float instSpeedX = static_cast<float>((static_cast<double>(df) / 60.0) / dtSec);
			st.measuredSpeedX = (st.measuredSpeedX <= 0.0f)
				? instSpeedX
				: (0.35f * instSpeedX + 0.65f * st.measuredSpeedX);
			st.lastSampleFrame = currentFrame;
			st.lastSampleMs = nowMs;
		}

		const uint32_t ahead = (liveEdgeFrame > currentFrame) ? (liveEdgeFrame - currentFrame) : 0u;
		const uint32_t remainingFrames = (ahead > effectiveTargetBuffer) ? (ahead - effectiveTargetBuffer) : 0u;
		const float remainingSec = static_cast<float>(remainingFrames) / 60.0f;
		const uint64_t totalElapsedMs = (nowMs >= st.startedAtMs) ? (nowMs - st.startedAtMs) : 0u;
		if (st.measuredSpeedX >= kSlowCatchupSpeedThreshold)
		{
			st.slow = false;
			const float netGain = gameEnded ? st.measuredSpeedX : std::max(0.25f, st.measuredSpeedX - 1.0f);
			st.etaSeconds = (remainingFrames > 0u)
				? std::clamp<uint32_t>(static_cast<uint32_t>(std::ceil(remainingSec / netGain)), 1u, 999u)
				: 1u;
		}
		else if (totalElapsedMs >= 1000u && st.measuredSpeedX > 0.0f && st.measuredSpeedX < kSlowCatchupSpeedThreshold)
		{
			st.slow = true;
			st.etaSeconds = 0u;
		}
		else
		{
			st.slow = false;
			st.etaSeconds = 0u;
		}
	}

	uint64_t ComputeSpectatePaceDeadlineNs(uint64_t lastPacedNs,
	                                       uint64_t nowNs,
	                                       float targetSpeed) noexcept
	{
		if (!std::isfinite(targetSpeed))
			targetSpeed = 1.0f;
		const double clampedSpeed = std::clamp(static_cast<double>(targetSpeed), 0.5, 2.0);
		const uint64_t framePeriodNs = static_cast<uint64_t>(
			std::llround(1'000'000'000.0 / (60.0 * clampedSpeed)));
		constexpr uint64_t kMaxAnchorSlipNs = 100'000'000ull; // 100 ms re-anchor threshold
		if (lastPacedNs == 0u || nowNs > lastPacedNs + kMaxAnchorSlipNs)
			return nowNs;
		const uint64_t nextDeadline = lastPacedNs + framePeriodNs;
		return (nextDeadline > nowNs) ? nextDeadline : nowNs;
	}

	bool IsCurrentSpectateGameFinished(bool matchLaunchedForCurrentFile,
	                                   smash4_online::SpectatePlaybackPhase clientPhase,
	                                   bool curCut,
	                                   uint32_t bufferedAheadFrames,
	                                   bool baseSnapshotReady,
	                                   bool headerArmed,
	                                   bool streamOver,
	                                   bool hasNextQueued) noexcept
	{
		if (!matchLaunchedForCurrentFile)
		{
			// Once BaseSnapshot is ready and the active .sm4live file has been tailed, an
			// unlaunchable cut file (no S4SH header and 0 buffered frames) must NOT trap
			// the viewer in "loading" forever (BrawlOnline ReplayPlayback.cpp:502-562 parity).
			return baseSnapshotReady && !headerArmed && curCut &&
			       bufferedAheadFrames == 0u && (streamOver || hasNextQueued);
		}
		return (clientPhase == smash4_online::SpectatePlaybackPhase::kGameEnded) ||
		       (curCut && bufferedAheadFrames == 0u);
	}

	const char* ComputeSpectateStatusState(const SpectateStatusInputs& in) noexcept
	{
		if (in.exitRequested)
			return "close";
		if (in.dlcStageColdBlocked || in.clientPhase == smash4_online::SpectatePlaybackPhase::kError)
			return "error";
		if (in.dlcStageStandby)
		{
			if (in.hasNextQueued)
				return "between";
			if (in.streamOver)
			{
				if (in.holdEndedFrame)
					return "ended";
				if (in.autoPlay)
					return "next";
				if (in.closeOnEnd)
					return "close";
				return "ended";
			}
			return "between";
		}

		const bool gameFinished = IsCurrentSpectateGameFinished(
			in.matchLaunchedForCurrentFile,
			in.clientPhase,
			in.curCut,
			in.bufferedAheadFrames,
			in.baseSnapshotReady,
			in.headerArmed,
			in.streamOver,
			in.hasNextQueued);
		if (gameFinished)
		{
			if (in.hasNextQueued)
				return "between";
			if (in.streamOver)
			{
				if (in.holdEndedFrame)
					return "ended";
				if (in.autoPlay)
					return "next";
				if (in.closeOnEnd)
					return "close";
				return "ended";
			}
			return "between";
		}

		if (!in.matchLaunchedForCurrentFile)
			return "loading";
		if (!in.userDroppedCatchUp &&
		    (in.clientPhase == smash4_online::SpectatePlaybackPhase::kCatchingUp || in.forceCatchUp))
			return "seeking";
		const bool drainingCutFile = in.curCut && in.bufferedAheadFrames > 0u;
		if (!drainingCutFile &&
		    (in.clientPhase == smash4_online::SpectatePlaybackPhase::kBufferingInitial ||
		     in.clientPhase == smash4_online::SpectatePlaybackPhase::kUnderrunBuffering ||
		     in.clientPhase == smash4_online::SpectatePlaybackPhase::kWaitingForStream))
			return "waiting";
		return "playing";
	}

	bool ValidateSpectateContainedPath(std::string_view rawPath,
	                                   const fs::path& commDir,
	                                   fs::path& outPath)
	{
		outPath.clear();
		if (rawPath.empty() || commDir.empty())
			return false;
		for (unsigned char c : rawPath)
		{
			if (c < 0x20u)
				return false;
		}
#if !defined(_WIN32)
		// On POSIX, backslashes and Windows drive prefixes (e.g. "C:\Windows\...") are not
		// path separators or roots to std::filesystem::path; reject them fail-closed so
		// Windows-formatted outside/traversal paths can never pass containment as filenames.
		if (rawPath.find('\\') != std::string_view::npos)
			return false;
		if (rawPath.size() >= 2u &&
		    ((rawPath[0] >= 'A' && rawPath[0] <= 'Z') || (rawPath[0] >= 'a' && rawPath[0] <= 'z')) &&
		    rawPath[1] == ':')
			return false;
#endif
		const fs::path rawP{ std::string(rawPath) };
		for (const auto& part : rawP)
		{
			if (part == "..")
				return false;
		}

		std::error_code ec;
		fs::path baseRoot = fs::weakly_canonical(commDir, ec);
		if (ec || baseRoot.empty())
			baseRoot = commDir.lexically_normal();
		if (baseRoot.empty())
			return false;

		const fs::path candidate = rawP.is_absolute() ? rawP : (baseRoot / rawP);
		const fs::path candNorm = candidate.lexically_normal();
		for (const auto& part : candNorm)
		{
			if (part == "..")
				return false;
		}

		ec.clear();
		fs::path candCanon = fs::weakly_canonical(candNorm, ec);
		if (ec || candCanon.empty())
			candCanon = candNorm;

		// Verify candCanon is strictly contained under baseRoot (component-by-component prefix match).
		auto bIt = baseRoot.begin();
		auto cIt = candCanon.begin();
		for (; bIt != baseRoot.end(); ++bIt, ++cIt)
		{
			if (bIt->empty())
				continue;
			if (cIt == candCanon.end() || !PathComponentEquals(*bIt, *cIt))
				return false;
		}
		// Reject pointing directly at baseRoot directory itself (must be a file inside baseRoot).
		if (cIt == candCanon.end())
			return false;

		// Reject symlinks and NTFS junctions/reparse points along every component below baseRoot.
		fs::path walk = baseRoot;
		for (; cIt != candCanon.end(); ++cIt)
		{
			if (cIt->empty())
				continue;
			walk /= *cIt;
			if (IsSymlinkOrReparsePoint(walk))
				return false;
		}
		if (IsSymlinkOrReparsePoint(candNorm))
			return false;

		outPath = std::move(candCanon);
		return true;
	}

	bool ParseCommJson(std::string_view jsonText,
	                   const fs::path& commFilePath,
	                   CommConfig& out)
	{
		out = {};
		const std::string text(jsonText);
		if (text.empty() || !ForGloryOnline::Hygiene::ValidateJsonNestingDepth(text))
			return false;
		picojson::value v;
		if (!picojson::parse(v, text).empty() || !v.is<picojson::object>())
			return false;
		const auto& o = v.get<picojson::object>();

		auto str = [&](const char* k) -> std::string {
			auto it = o.find(k);
			return (it != o.end() && it->second.is<std::string>()) ? it->second.get<std::string>() : std::string{};
		};
		auto bl = [&](const char* k, bool def) -> bool {
			auto it = o.find(k);
			return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : def;
		};

		const fs::path commDir = commFilePath.has_parent_path() ? commFilePath.parent_path() : fs::path{};

		out.mode = str("mode");
		out.commandId = str("commandId");
		out.streamOver = bl("streamOver", false);
		out.closeOnEnd = bl("closeOnEnd", false);
		out.autoPlay = bl("autoPlay", false);
		out.banner = str("banner");

		if (auto it = o.find("game"); it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()) && it->second.get<double>() > 0.0)
			out.explicitGame = static_cast<uint32_t>(it->second.get<double>());

		auto pushValidatedQueuePath = [&](const std::string& raw, bool cut) {
			fs::path safePath;
			if (ValidateSpectateContainedPath(raw, commDir, safePath))
				out.queue.push_back(CommQueueEntry{ safePath.string(), cut });
		};

		if (auto qit = o.find("queue"); qit != o.end() && qit->second.is<picojson::array>())
		{
			for (const auto& item : qit->second.get<picojson::array>())
			{
				if (item.is<std::string>() && !item.get<std::string>().empty())
				{
					pushValidatedQueuePath(item.get<std::string>(), false);
				}
				else if (item.is<picojson::object>())
				{
					const auto& io = item.get<picojson::object>();
					auto pit = io.find("path");
					if (pit != io.end() && pit->second.is<std::string>() && !pit->second.get<std::string>().empty())
					{
						const bool cut = (io.find("cut") != io.end() && io.at("cut").is<bool>()) ? io.at("cut").get<bool>() : false;
						pushValidatedQueuePath(pit->second.get<std::string>(), cut);
					}
				}
			}
		}

		// Flat direct schema support: `{ "file": ".../1.sm4live", "game": 1, "closeOnEnd": true, ... }`
		if (out.queue.empty())
		{
			std::string filePath = str("file");
			if (filePath.empty())
				filePath = str("replay");
			if (!filePath.empty())
				pushValidatedQueuePath(filePath, false);
		}

		const std::string commStr = commFilePath.string();
		auto resolveSidecarPath = [&](const char* key, const char* defaultSuffix) -> std::string {
			const std::string explicitRaw = str(key);
			if (!explicitRaw.empty())
			{
				fs::path safePath;
				return ValidateSpectateContainedPath(explicitRaw, commDir, safePath) ? safePath.string() : std::string{};
			}
			if (!commStr.empty())
			{
				fs::path safePath;
				return ValidateSpectateContainedPath(commStr + defaultSuffix, commDir, safePath) ? safePath.string() : std::string{};
			}
			return {};
		};
		out.chatPath = resolveSidecarPath("chatPath", ".chat.json");
		out.spectatorsPath = resolveSidecarPath("spectatorsPath", ".spectators.json");
		out.statusPath = resolveSidecarPath("statusPath", ".status.json");

		return !out.queue.empty() || !out.commandId.empty() || out.streamOver;
	}

	bool ParseMultiviewWindowJson(std::string_view jsonText, MultiviewWindowPlacement& out)
	{
		out = {};
		const std::string text(jsonText);
		if (text.empty() || !ForGloryOnline::Hygiene::ValidateJsonNestingDepth(text))
			return false;
		picojson::value v;
		if (!picojson::parse(v, text).empty() || !v.is<picojson::object>())
			return false;
		const auto& o = v.get<picojson::object>();
		auto readInt = [&](const char* key, int32_t& dst) -> bool {
			auto it = o.find(key);
			if (it == o.end() || !it->second.is<double>())
				return false;
			const double d = it->second.get<double>();
			if (!std::isfinite(d) || d < -32768.0 || d > 32768.0)
				return false;
			dst = static_cast<int32_t>(std::llround(d));
			return true;
		};
		if (!readInt("x", out.x) || !readInt("y", out.y) || !readInt("width", out.width) || !readInt("height", out.height))
			return false;
		if (out.width < 64 || out.height < 64)
			return false;
		if (auto it = o.find("raise"); it != o.end() && it->second.is<double>())
		{
			const double d = it->second.get<double>();
			if (std::isfinite(d) && d >= 0.0)
				out.raise = static_cast<uint64_t>(d);
		}
		if (auto it = o.find("multiview"); it != o.end() && it->second.is<bool>())
			out.multiview = it->second.get<bool>();
		if (auto it = o.find("zoomed"); it != o.end() && it->second.is<bool>())
			out.zoomed = it->second.get<bool>();
		return true;
	}

	bool ParseSpectatorChatJson(std::string_view jsonText,
	                            ChatSnapshot& inOut,
	                            std::string* doneRunOut,
	                            uint64_t* doneSeqOut)
	{
		const std::string text(jsonText);
		if (text.empty() || !ForGloryOnline::Hygiene::ValidateJsonNestingDepth(text))
			return false;
		picojson::value v;
		if (!picojson::parse(v, text).empty() || !v.is<picojson::object>())
			return false;
		const auto& o = v.get<picojson::object>();
		auto strOf = [](const picojson::object& obj, const char* k) -> std::string {
			auto it = obj.find(k);
			return (it != obj.end() && it->second.is<std::string>()) ? it->second.get<std::string>() : std::string{};
		};

		const std::string stream = strOf(o, "stream");
		if (stream.empty())
		{
			inOut.active = false;
			return true;
		}
		inOut.active = true;
		inOut.streamId = stream;
		inOut.localUid = strOf(o, "you");
		inOut.over = (o.find("over") != o.end() && o.at("over").is<bool>()) ? o.at("over").get<bool>() : false;
		if (auto it = o.find("count"); it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()) && it->second.get<double>() >= 0.0)
			inOut.viewers = static_cast<uint32_t>(it->second.get<double>());

		std::unordered_set<std::string> hiddenSet;
		inOut.hiddenUids.clear();
		if (auto hit = o.find("hidden"); hit != o.end() && hit->second.is<picojson::array>())
		{
			for (const auto& hv : hit->second.get<picojson::array>())
			{
				if (hv.is<std::string>() && !hv.get<std::string>().empty())
				{
					hiddenSet.insert(hv.get<std::string>());
					inOut.hiddenUids.push_back(hv.get<std::string>());
				}
			}
		}

		inOut.members.clear();
		if (auto sit = o.find("spectators"); sit != o.end() && sit->second.is<picojson::array>())
		{
			int colorIdx = 0;
			for (const auto& sv : sit->second.get<picojson::array>())
			{
				if (!sv.is<picojson::object>())
					continue;
				const auto& so = sv.get<picojson::object>();
				BrawlOnlineCore::ChatMemberView mv{};
				mv.uid = strOf(so, "uid");
				mv.name = strOf(so, "name");
				mv.code = strOf(so, "code");
				mv.isMe = (!inOut.localUid.empty() && mv.uid == inOut.localUid);
				mv.hasKey = false; // Spectator chat is unencrypted (no padlock).
				mv.hidden = hiddenSet.count(mv.uid) > 0u;
				mv.color = colorIdx++ % 4;
				if (!mv.name.empty())
					inOut.members.push_back(std::move(mv));
			}
		}

		inOut.lines.clear();
		if (auto lit = o.find("lines"); lit != o.end() && lit->second.is<picojson::array>())
		{
			for (const auto& lv : lit->second.get<picojson::array>())
			{
				if (!lv.is<picojson::object>())
					continue;
				const auto& lo = lv.get<picojson::object>();
				BrawlOnlineCore::ChatMessageView cv{};
				if (auto idIt = lo.find("id"); idIt != lo.end() && idIt->second.is<double>() && std::isfinite(idIt->second.get<double>()) && idIt->second.get<double>() >= 0.0)
					cv.id = static_cast<uint64_t>(idIt->second.get<double>());
				const std::string notice = strOf(lo, "notice");
				if (!notice.empty())
				{
					cv.kind = 2u; // System
					cv.text = notice;
				}
				else
				{
					cv.uid = strOf(lo, "uid");
					cv.sender = strOf(lo, "name");
					cv.text = strOf(lo, "text");
					const bool isOwn = (!inOut.localUid.empty() && cv.uid == inOut.localUid);
					cv.kind = isOwn ? 1u : 0u; // 1=Own, 0=Peer
					cv.color = static_cast<int>(Fnv1a64(cv.uid) % 4u);
				}
				inOut.lines.push_back(std::move(cv));
			}
		}

		if (doneRunOut || doneSeqOut)
		{
			if (auto dit = o.find("done"); dit != o.end() && dit->second.is<picojson::object>())
			{
				const auto& d = dit->second.get<picojson::object>();
				if (doneRunOut)
					*doneRunOut = strOf(d, "run");
				if (doneSeqOut)
				{
					auto sq = d.find("seq");
					if (sq != d.end() && sq->second.is<double>() && std::isfinite(sq->second.get<double>()) && sq->second.get<double>() >= 0.0)
						*doneSeqOut = static_cast<uint64_t>(sq->second.get<double>());
				}
			}
		}

		++inOut.serial;
		return true;
	}

	bool ParseSpectatorListJson(std::string_view jsonText, ChatSnapshot& inOut)
	{
		const std::string text(jsonText);
		if (text.empty() || !ForGloryOnline::Hygiene::ValidateJsonNestingDepth(text))
			return false;
		picojson::value v;
		if (!picojson::parse(v, text).empty() || !v.is<picojson::object>())
			return false;
		const auto& o = v.get<picojson::object>();
		if (auto it = o.find("count"); it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()) && it->second.get<double>() >= 0.0)
			inOut.spectatorsListCount = static_cast<uint32_t>(it->second.get<double>());
		inOut.spectatorsListMore = (o.find("more") != o.end() && o.at("more").is<bool>()) ? o.at("more").get<bool>() : false;
		inOut.spectatorsList.clear();
		auto nit = o.find("names");
		if (nit == o.end() || !nit->second.is<picojson::array>())
			nit = o.find("viewers");
		if (nit != o.end() && nit->second.is<picojson::array>())
		{
			int colorIdx = 0;
			for (const auto& nv : nit->second.get<picojson::array>())
			{
				if (!nv.is<picojson::object>())
					continue;
				const auto& no = nv.get<picojson::object>();
				BrawlOnlineCore::ChatMemberView mv{};
				if (auto it = no.find("uid"); it != no.end() && it->second.is<std::string>())
					mv.uid = it->second.get<std::string>();
				if (auto it = no.find("name"); it != no.end() && it->second.is<std::string>())
					mv.name = it->second.get<std::string>();
				if (auto it = no.find("code"); it != no.end() && it->second.is<std::string>())
					mv.code = it->second.get<std::string>();
				mv.hasKey = false;
				mv.color = colorIdx++ % 4;
				if (!mv.name.empty())
					inOut.spectatorsList.push_back(std::move(mv));
			}
		}
		++inOut.serial;
		return true;
	}

	void PopulateSpectateHeaderMetaAndS4msRules(const Smash4Online::MatchSetup& setup,
	                                            const SpectateHeaderRuleInputs& rules,
	                                            smash4_online::MatchSetupPacket& inOutS4ms,
	                                            std::string& outMetaJson)
	{
		const uint8_t effStyle = (rules.style <= 2u) ? rules.style : 1u;
		const uint8_t effDamageRatio = std::clamp<uint8_t>(
			rules.damageRatio,
			smash4_online::kMatchSetupMinLaunchRateX10,
			smash4_online::kMatchSetupMaxLaunchRateX10);
		const uint8_t effItemFreq = std::min<uint8_t>(rules.itemFrequency, 3u);
		const uint8_t effHandicapMode = (rules.handicapMode == 2u) ? 2u : 0u;
		const uint16_t effMaxHandicapPct = (effHandicapMode == 2u)
			? std::min<uint16_t>(rules.maxHandicapPct, 300u)
			: 0u;

		inOutS4ms.launch_rate_x10 = effDamageRatio;
		if (effItemFreq > 0u)
			inOutS4ms.ruleset_bits |= smash4_online::kRuleItemsOn;
		else
			inOutS4ms.ruleset_bits &= ~smash4_online::kRuleItemsOn;
		inOutS4ms.stock_count = (effStyle == 0u)
			? 0u
			: std::clamp<uint8_t>(setup.stockCount, 1u, smash4_online::kMatchSetupMaxStockCount);

		auto populateObject = [&](bool includeBaseInfo) -> std::string {
			picojson::object smetaInfo;
			if (includeBaseInfo && !rules.baseInfoJson.empty() &&
			    ForGloryOnline::Hygiene::ValidateJsonNestingDepth(rules.baseInfoJson))
			{
				picojson::value parsedInfo;
				if (picojson::parse(parsedInfo, rules.baseInfoJson).empty() &&
				    parsedInfo.is<picojson::object>())
				{
					smetaInfo = parsedInfo.get<picojson::object>();
				}
			}
			if (smetaInfo.empty())
			{
				if (!rules.matchId.empty())
					smetaInfo["matchId"] = picojson::value(rules.matchId);
				smetaInfo["game"] = picojson::value(static_cast<double>(rules.gameNumber));
				smetaInfo["stageId"] = picojson::value(static_cast<double>(setup.stageId));
				smetaInfo["stockCount"] = picojson::value(static_cast<double>(setup.stockCount));
				smetaInfo["timeMinutes"] = picojson::value(static_cast<double>(setup.timeMinutes));
			}

			smetaInfo["modKey"] = picojson::value(rules.modKey);
			const bool isNonVanillaMod = !rules.modKey.empty() && rules.modKey != "vanilla";
			smetaInfo["isMod"] = picojson::value(isNonVanillaMod);
			smetaInfo["competitiveTimeoutTiebreak"] = picojson::value(setup.competitiveTimeoutTiebreak);
			if (!rules.modLabel.empty())
				smetaInfo["modLabel"] = picojson::value(rules.modLabel);

			smetaInfo["style"] = picojson::value(static_cast<double>(effStyle));
			smetaInfo["damageRatio"] = picojson::value(static_cast<double>(effDamageRatio));
			smetaInfo["itemFrequency"] = picojson::value(static_cast<double>(effItemFreq));
			const bool hasItemMask = (effItemFreq > 0u) &&
				((rules.itemSwitchMask[0] | rules.itemSwitchMask[1] | rules.itemSwitchMask[2]) != 0u);
			if (hasItemMask)
			{
				picojson::array maskArr;
				for (uint32_t w : rules.itemSwitchMask)
					maskArr.emplace_back(static_cast<double>(w));
				smetaInfo["itemSwitchMask"] = picojson::value(std::move(maskArr));
			}
			else
			{
				smetaInfo.erase("itemSwitchMask");
			}
			smetaInfo["scoreDisplay"] = picojson::value(rules.scoreDisplay);
			smetaInfo["damageGauge"] = picojson::value(rules.damageGauge);
			smetaInfo["handicapMode"] = picojson::value(static_cast<double>(effHandicapMode));
			smetaInfo["maxHandicapPct"] = picojson::value(static_cast<double>(effMaxHandicapPct));
			smetaInfo["substageVariant"] = picojson::value(static_cast<double>(std::clamp<int8_t>(setup.substageVariant, 0, 2)));
			smetaInfo["pauseEnabled"] = picojson::value(rules.pauseEnabled);
			if (setup.casual.has_non_default())
			{
				std::array<uint8_t, smash4_online::kS4rcWireBytes> s4rc{};
				if (smash4_online::encode_s4rc_trailer(setup.casual, s4rc))
				{
					smetaInfo["casualS4rcHex"] = picojson::value(
						smash4_online::bytes_to_lower_hex(s4rc.data(), s4rc.size()));
				}
			}
			else
			{
				smetaInfo.erase("casualS4rcHex");
			}

			uint16_t maxSlotHandicapPct = 0u;
			picojson::array playersArr;
			picojson::array miisArr;
			for (uint8_t s = 0u; s < 8u; ++s)
			{
				const auto& ps = setup.players[s];
				if (!ps.active)
					continue;
				uint8_t effSlotHcIdx = 0u;
				if (effHandicapMode == 2u && effMaxHandicapPct > 0u)
				{
					effSlotHcIdx = smash4_online::guest_layout::clamp_handicap_idx(ps.handicapIdx, effMaxHandicapPct);
					const uint16_t slotPct = smash4_online::guest_layout::handicap_damage_for_idx(effSlotHcIdx);
					maxSlotHandicapPct = std::max<uint16_t>(maxSlotHandicapPct, slotPct);
				}

				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				if (!ps.displayName.empty())
					po["displayName"] = picojson::value(smash4_online::sanitize_replay_display_text(ps.displayName, 32u));
				if (!ps.connectCode.empty())
					po["connectCode"] = picojson::value(smash4_online::sanitize_replay_display_text(ps.connectCode, 16u));
				if (!ps.nametag.empty())
					po["nametag"] = picojson::value(smash4_online::sanitize_replay_display_text(ps.nametag, 32u));
				po["handicapIdx"] = picojson::value(static_cast<double>(effSlotHcIdx));
				const uint8_t cleanPortColor = ForGloryOnline::Hygiene::SanitizePortColor(ps.portColor);
				if (cleanPortColor != ForGloryOnline::Hygiene::kS4msPortColorUnset)
					po["portColor"] = picojson::value(static_cast<double>(cleanPortColor));
				const bool isMii = (ps.fighterId >= 1u && ps.fighterId <= 3u);
				const bool hasNonZeroSpecial =
					ps.customSpecials[0] != 0u || ps.customSpecials[1] != 0u ||
					ps.customSpecials[2] != 0u || ps.customSpecials[3] != 0u;
				if (setup.customSpecialsEnabled || isMii || hasNonZeroSpecial)
				{
					picojson::array spArr;
					for (uint8_t sp : ps.customSpecials)
						spArr.emplace_back(static_cast<double>(sp <= 2u ? sp : 0u));
					po["customSpecials"] = picojson::value(std::move(spArr));
				}
				if (setup.casual.equipment_mode != 0u)
				{
					const auto resolvedEq = setup.casual.resolve_slot_equipment(true, ps.equipment);
					if (!resolvedEq.is_neutral())
					{
						picojson::object eo;
						eo["attack"] = picojson::value(static_cast<double>(resolvedEq.attack));
						eo["defense"] = picojson::value(static_cast<double>(resolvedEq.defense));
						eo["speed"] = picojson::value(static_cast<double>(resolvedEq.speed));
						picojson::array barr;
						for (uint8_t b : resolvedEq.bonus_ids)
							barr.emplace_back(static_cast<double>(b));
						eo["bonuses"] = picojson::value(std::move(barr));
						po["equipment"] = picojson::value(std::move(eo));
					}
				}
				playersArr.emplace_back(std::move(po));

				if (isMii)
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
						    !smash4_online::sanitize_custom_mii_sync_record(rec, setup.allowCustomMiiSize))
						{
							(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
						}
					}
					else
					{
						(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
					}
					rec.fav_color = smash4_online::extract_ffl_fav_color(rec.ffl_store_data.data());
					picojson::object mo;
					mo["slot"] = picojson::value(static_cast<double>(s));
					mo["miiClass"] = picojson::value(static_cast<double>(rec.mii_class));
					mo["voice"] = picojson::value(static_cast<double>(rec.voice));
					mo["hatId"] = picojson::value(static_cast<double>(rec.hat_id));
					mo["outfitId"] = picojson::value(static_cast<double>(rec.outfit_id));
					mo["favColor"] = picojson::value(static_cast<double>(rec.fav_color));
					mo["customSize"] = picojson::value(rec.has_custom_size());
					picojson::array spArr;
					for (uint8_t sp : ps.customSpecials)
						spArr.emplace_back(static_cast<double>(sp <= 2u ? sp : 0u));
					mo["specials"] = picojson::value(std::move(spArr));
					mo["storeDataHex"] = picojson::value(
						smash4_online::bytes_to_lower_hex(rec.ffl_store_data.data(), rec.ffl_store_data.size()));
					miisArr.emplace_back(std::move(mo));
				}
			}

			smetaInfo["handicapPct"] = picojson::value(static_cast<double>(maxSlotHandicapPct));
			smetaInfo["players"] = picojson::value(std::move(playersArr));
			if (!miisArr.empty())
				smetaInfo["miis"] = picojson::value(std::move(miisArr));
			else
				smetaInfo.erase("miis");

			return picojson::value(std::move(smetaInfo)).serialize();
		};

		constexpr size_t kMaxCompactMetaJsonBytes = 16u * 1024u;
		outMetaJson = populateObject(/*includeBaseInfo=*/true);
		if (outMetaJson.size() >= kMaxCompactMetaJsonBytes)
			outMetaJson = populateObject(/*includeBaseInfo=*/false);
	}

	bool BuildMatchSetupFromSpectateHeader(const smash4_online::SpectateStreamHeader& hdr,
	                                       const smash4_online::MatchSetupPacket& s4ms,
	                                       Smash4Online::MatchSetup& outSetup,
	                                       uint8_t& outGcMask,
	                                       Smash4Online::ReplayRuleOverrides* outRuleOverrides)
	{
		if (s4ms.players.size() < 2u)
			return false;
		outSetup = {};
		outGcMask = 0u;

		Smash4Online::ReplayRuleOverrides ruleOverrides = Smash4Online::ResolveReplayRuleOverridesFromMeta(
			/*hasMatchSetup=*/true,
			s4ms.stock_count,
			s4ms.launch_rate_x10,
			s4ms.ruleset_bits,
			/*replayFlags=*/0u,
			/*replayHandicapPct=*/0u);

		outSetup.stageId = static_cast<uint8_t>(std::min<uint16_t>(s4ms.stage_id, 255u));
		outSetup.stageForm = s4ms.stage_form;
		outSetup.bgmId = 0xFFu;
		outSetup.substageVariant = 0;
		outSetup.stockCount = (s4ms.stock_count > 0u)
			? std::clamp<uint8_t>(s4ms.stock_count, 1u, 99u)
			: 2u;
		outSetup.timeMinutes = static_cast<uint8_t>(std::min<uint32_t>(99u, (static_cast<uint32_t>(s4ms.time_seconds) + 59u) / 60u));
		outSetup.teamBattle = (s4ms.ruleset_bits & smash4_online::kRuleTeamsOn) != 0u;
		outSetup.teamAttack = (s4ms.ruleset_bits & smash4_online::kRuleTeamAttack) != 0u;
		outSetup.allowCustomMiiSize = (s4ms.ruleset_bits & smash4_online::kRuleCustomMiiSize) != 0u;
		outSetup.customSpecialsEnabled = (s4ms.ruleset_bits & smash4_online::kRuleCustomsOn) != 0u;
		outSetup.pauseEnabled = false;
		outSetup.autoSkipResults = true;
		outSetup.saltyRunback = false;
		outSetup.rankedMode = false;
		outSetup.competitiveTimeoutTiebreak = Smash4Online::ShouldUseCompetitiveTimeoutTiebreak(
			/*isOnlineMatch=*/true,
			s4ms.mode == smash4_online::kMatchModeRanked,
			s4ms.mode == smash4_online::kMatchModeRoom || s4ms.mode == smash4_online::kMatchModeRoomSet,
			s4ms.mode == smash4_online::kMatchModeUnranked || s4ms.mode == smash4_online::kMatchModeDirect,
			s4ms.mode == smash4_online::kMatchModeRoomSet ? 3u : 0u,
			outSetup.teamBattle,
			static_cast<uint8_t>(s4ms.players.size()));
		outSetup.startNetSession = false;
		outSetup.matchSeed = s4ms.match_seed;

		// Determine whether mod key-config substick/extended action IDs should be preserved
		// (e.g. 4xM / custom mods) vs strictly clamped to Vanilla Smash 4 action IDs.
		bool allowModKeyConfig = false;
		bool hasMetaHandicapMode = false;
		uint8_t metaHandicapMode = 0u;
		uint16_t metaMaxHandicapPct = 0u;
		uint16_t metaHandicapPct = 0u;
		picojson::value parsedMeta;
		bool hasMetaObj = false;
		if (!hdr.meta_json.empty() && ForGloryOnline::Hygiene::ValidateJsonNestingDepth(hdr.meta_json))
		{
			if (picojson::parse(parsedMeta, hdr.meta_json).empty() && parsedMeta.is<picojson::object>())
			{
				hasMetaObj = true;
				const auto& mo = parsedMeta.get<picojson::object>();
				if (auto it = mo.find("competitiveTimeoutTiebreak"); it != mo.end() && it->second.is<bool>())
					outSetup.competitiveTimeoutTiebreak = it->second.get<bool>();
				if (auto it = mo.find("isMod"); it != mo.end() && it->second.is<bool>() && it->second.get<bool>())
					allowModKeyConfig = true;
				if (auto it = mo.find("modKey"); it != mo.end() && it->second.is<std::string>())
				{
					std::string mk = it->second.get<std::string>();
					for (char& c : mk)
						if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
					if (!mk.empty() && mk != "vanilla")
						allowModKeyConfig = true;
				}
				if (auto it = mo.find("stockCount"); s4ms.stock_count == 0u && it != mo.end() && it->second.is<double>())
					outSetup.stockCount = static_cast<uint8_t>(SafeIntFromDouble(it->second.get<double>(), 1, 99, 2));
				if (auto it = mo.find("substageVariant"); it != mo.end() && it->second.is<double>())
					outSetup.substageVariant = static_cast<int8_t>(SafeIntFromDouble(it->second.get<double>(), 0, 2, 0));
				if (auto it = mo.find("pauseEnabled"); it != mo.end() && it->second.is<bool>())
					outSetup.pauseEnabled = it->second.get<bool>();
				if (auto it = mo.find("casualS4rcHex"); it != mo.end() && it->second.is<std::string>())
				{
					std::array<uint8_t, smash4_online::kS4rcWireBytes> s4rc{};
					if (smash4_online::hex_to_bytes_exact(it->second.get<std::string>(), s4rc.data(), s4rc.size()))
					{
						smash4_online::RoomCasualRules decoded{};
						if (smash4_online::decode_s4rc_trailer(s4rc.data(), s4rc.size(), decoded))
						{
							outSetup.casual = decoded;
							outSetup.casual.show_results = false; // Spectators & RoomWatch always skip Results cleanly
							if (outSetup.casual.sudden_death_mode != 0u)
								outSetup.competitiveTimeoutTiebreak = false;
						}
					}
				}
				bool hadScoreDisplay = false;
				if (auto it = mo.find("style"); it != mo.end() && it->second.is<double>())
					ruleOverrides.style = static_cast<uint8_t>(SafeIntFromDouble(it->second.get<double>(), 0, 2, ruleOverrides.style));
				if (auto it = mo.find("damageRatio"); it != mo.end() && it->second.is<double>())
					ruleOverrides.damageRatio = static_cast<uint8_t>(SafeIntFromDouble(it->second.get<double>(), 5, 20, ruleOverrides.damageRatio));
				if (auto it = mo.find("itemFrequency"); it != mo.end() && it->second.is<double>())
					ruleOverrides.itemFrequency = static_cast<uint8_t>(SafeIntFromDouble(it->second.get<double>(), 0, 3, ruleOverrides.itemFrequency));
				if (auto it = mo.find("scoreDisplay"); it != mo.end() && it->second.is<bool>())
				{
					ruleOverrides.scoreDisplay = it->second.get<bool>();
					hadScoreDisplay = true;
				}
				if (!hadScoreDisplay)
					ruleOverrides.scoreDisplay = (ruleOverrides.style == 0u);
				if (auto it = mo.find("damageGauge"); it != mo.end() && it->second.is<bool>())
					ruleOverrides.damageGauge = it->second.get<bool>();
				if (auto mit = mo.find("itemSwitchMask"); mit != mo.end() && mit->second.is<picojson::array>())
				{
					const auto& arr = mit->second.get<picojson::array>();
					for (size_t i = 0u; i < 3u && i < arr.size(); ++i)
					{
						if (arr[i].is<double>() && std::isfinite(arr[i].get<double>()))
						{
							const double dv = std::clamp(arr[i].get<double>(), 0.0, 4294967295.0);
							ruleOverrides.itemSwitchMask[i] = static_cast<uint32_t>(dv);
						}
					}
				}
				if (auto it = mo.find("handicapMode"); it != mo.end() && it->second.is<double>())
				{
					hasMetaHandicapMode = true;
					metaHandicapMode = static_cast<uint8_t>(SafeIntFromDouble(it->second.get<double>(), 0, 2, 0));
				}
				if (auto it = mo.find("maxHandicapPct"); it != mo.end() && it->second.is<double>())
					metaMaxHandicapPct = static_cast<uint16_t>(SafeIntFromDouble(it->second.get<double>(), 0, 300, 0));
				if (auto it = mo.find("handicapPct"); it != mo.end() && it->second.is<double>())
					metaHandicapPct = static_cast<uint16_t>(SafeIntFromDouble(it->second.get<double>(), 0, 300, 0));
			}
		}
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		if (!allowModKeyConfig)
		{
			const std::string localMod = ForGloryOnline::CoreBackend::GetActiveModName();
			if (!localMod.empty() && localMod != "vanilla")
				allowModKeyConfig = true;
		}
#endif

		for (const auto& mp : s4ms.players)
		{
			if (mp.slot >= 8u)
				continue;
			auto& dst = outSetup.players[mp.slot];
			dst.active = true;
			dst.isCpu = false;
			dst.fighterId = static_cast<uint8_t>(std::min<uint16_t>(mp.fighter_id, 255u));
			dst.costumeId = mp.costume_id;
			dst.teamId = (mp.team_id < 4u) ? mp.team_id : 0u;
			dst.handicapIdx = 0u;
			dst.portColor = ForGloryOnline::Hygiene::kS4msPortColorUnset;
			if (mp.name_len > 0u)
			{
				dst.nametag = smash4_online::filter_synced_custom_nametag(
					smash4_online::decode_nametag_utf16be(mp.nametag_utf16be, mp.name_len));
			}
			// Honor true recorded pad_type matching Smash4MatchSetup.cpp (GC -> HPAD 9+slot,
			// native Wiimote/Nunchuk -> packed KPAD 2+ch, legacy Pro/GamePad -> VPAD 0 / KPAD slot+1).
			if (smash4_online::is_native_kpad_pad_type(mp.pad_type))
			{
				dst.padType = static_cast<uint8_t>(mp.pad_type);
			}
			else if (mp.pad_type == smash4_online::PadType::kGcc)
			{
				dst.padType = 0u;
				dst.padSlot = static_cast<int8_t>(9 + mp.slot);
				outGcMask |= static_cast<uint8_t>(1u << mp.slot);
			}
			else
			{
				dst.padType = 0u;
				dst.padSlot = (mp.slot == 0u) ? 0 : static_cast<int8_t>(mp.slot + 1u);
			}
			if (mp.has_s4cp)
			{
				dst.hasKeyConfig = true;
				dst.keyConfig = mp.key_config;
				smash4_online::sanitize_key_config(dst.keyConfig, allowModKeyConfig);
			}
		}
		Smash4Online::CanonicalizeHumanPadSlotsForMatch(outSetup, /*isForGloryMode=*/false, outGcMask);

		// Metadata enrichment (displayName, connectCode, nametag, handicapIdx, portColor,
		// customSpecials, miis[]) from S4SH meta_json.
		if (hasMetaObj)
		{
			const auto& mo = parsedMeta.get<picojson::object>();
			if (auto pit = mo.find("players"); pit != mo.end() && pit->second.is<picojson::array>())
			{
				for (const auto& pv : pit->second.get<picojson::array>())
				{
					if (!pv.is<picojson::object>())
						continue;
					const auto& po = pv.get<picojson::object>();
					const int slot = (po.find("slot") != po.end() && po.at("slot").is<double>())
						? SafeIntFromDouble(po.at("slot").get<double>(), -1, 7, -1)
						: -1;
					if (slot < 0 || slot >= 8 || !outSetup.players[slot].active)
						continue;
					auto& dst = outSetup.players[slot];
					if (auto it = po.find("displayName"); it != po.end() && it->second.is<std::string>())
						dst.displayName = smash4_online::sanitize_replay_display_text(it->second.get<std::string>(), 32u);
					if (auto it = po.find("connectCode"); it != po.end() && it->second.is<std::string>())
						dst.connectCode = smash4_online::sanitize_replay_display_text(it->second.get<std::string>(), 16u);
					if (auto it = po.find("nametag"); it != po.end() && it->second.is<std::string>())
						dst.nametag = smash4_online::filter_synced_custom_nametag(
							smash4_online::sanitize_replay_display_text(it->second.get<std::string>(), 32u));
					if (auto it = po.find("handicapIdx"); it != po.end() && it->second.is<double>())
					{
						dst.handicapIdx = static_cast<uint8_t>(SafeIntFromDouble(
							it->second.get<double>(),
							0,
							static_cast<int>(smash4_online::guest_layout::kMaxHandicapIdx),
							0));
					}
					if (auto it = po.find("portColor"); it != po.end() && it->second.is<double>())
					{
						const int rawCol = SafeIntFromDouble(it->second.get<double>(), 0, 255, 255);
						dst.portColor = ForGloryOnline::Hygiene::SanitizePortColor(static_cast<uint8_t>(rawCol));
					}
					if (auto sit = po.find("customSpecials"); sit != po.end() && sit->second.is<picojson::array>())
					{
						const auto& sarr = sit->second.get<picojson::array>();
						for (size_t si = 0u; si < 4u && si < sarr.size(); ++si)
						{
							if (sarr[si].is<double>())
								dst.customSpecials[si] = static_cast<uint8_t>(SafeIntFromDouble(sarr[si].get<double>(), 0, 2, 0));
						}
						dst.hasCustomSpecials = true;
					}
					if (auto eit = po.find("equipment"); eit != po.end() && eit->second.is<picojson::object>())
					{
						const auto& eo = eit->second.get<picojson::object>();
						auto ein = [&](const char* k, int lo, int hi, int d) {
							auto it2 = eo.find(k);
							return (it2 != eo.end() && it2->second.is<double>())
								? SafeIntFromDouble(it2->second.get<double>(), lo, hi, d)
								: d;
						};
						dst.equipment.attack = static_cast<int16_t>(ein("attack", -200, 200, 0));
						dst.equipment.defense = static_cast<int16_t>(ein("defense", -200, 200, 0));
						dst.equipment.speed = static_cast<int16_t>(ein("speed", -200, 200, 0));
						dst.equipment.bonus_ids = { smash4_online::kEquipBonusNone, smash4_online::kEquipBonusNone, smash4_online::kEquipBonusNone };
						if (auto bit = eo.find("bonuses"); bit != eo.end() && bit->second.is<picojson::array>())
						{
							const auto& barr = bit->second.get<picojson::array>();
							for (size_t bi = 0u; bi < 3u && bi < barr.size(); ++bi)
							{
								if (barr[bi].is<double>())
									dst.equipment.bonus_ids[bi] = static_cast<uint8_t>(SafeIntFromDouble(barr[bi].get<double>(), 0, 255, 255));
							}
						}
						dst.equipment = outSetup.casual.resolve_slot_equipment(/*in_room=*/true, dst.equipment);
					}
				}
			}

			if (auto mit = mo.find("miis"); mit != mo.end() && mit->second.is<picojson::array>())
			{
				for (const auto& item : mit->second.get<picojson::array>())
				{
					if (!item.is<picojson::object>())
						continue;
					const auto& mio = item.get<picojson::object>();
					const int slot = (mio.find("slot") != mio.end() && mio.at("slot").is<double>())
						? SafeIntFromDouble(mio.at("slot").get<double>(), -1, 7, -1)
						: -1;
					if (slot < 0 || slot >= 8 || !outSetup.players[slot].active)
						continue;
					auto hit = mio.find("storeDataHex");
					if (hit == mio.end() || !hit->second.is<std::string>())
						continue;
					smash4_online::CustomMiiSyncRecord rec{};
					if (!smash4_online::hex_to_bytes_exact(
					        hit->second.get<std::string>(),
					        rec.ffl_store_data.data(),
					        rec.ffl_store_data.size()))
						continue;
					auto mnum = [&](const char* k, int lo, int hi, int def) {
						auto it2 = mio.find(k);
						return (it2 != mio.end() && it2->second.is<double>())
							? SafeIntFromDouble(it2->second.get<double>(), lo, hi, def)
							: def;
					};
					rec.mii_class = static_cast<uint8_t>(mnum("miiClass", 0, 2, 0));
					rec.voice = static_cast<uint8_t>(mnum("voice", 0, 4, 0));
					rec.hat_id = static_cast<uint16_t>(mnum("hatId", 0, 97, 0));
					rec.outfit_id = static_cast<uint16_t>(mnum("outfitId", 0, 124, 0));
					rec.fav_color = static_cast<uint8_t>(mnum("favColor", 0, 11, 0));
					const bool customSize = (mio.find("customSize") != mio.end() && mio.at("customSize").is<bool>())
						? mio.at("customSize").get<bool>()
						: false;
					rec.flags = customSize ? smash4_online::kMiiSyncFlagCustomSize : 0u;
					if (smash4_online::extract_ffl_fav_color(rec.ffl_store_data.data()) == rec.fav_color &&
					    smash4_online::sanitize_custom_mii_sync_record(rec, outSetup.allowCustomMiiSize))
					{
						auto& dst = outSetup.players[slot];
						dst.hasMii = true;
						dst.miiClass = rec.mii_class;
						dst.miiVoice = rec.voice;
						dst.miiHatId = rec.hat_id;
						dst.miiOutfitId = rec.outfit_id;
						dst.miiFavColor = rec.fav_color;
						dst.miiCustomSize = rec.has_custom_size();
						dst.miiStoreData = rec.ffl_store_data;
						if (auto sit = mio.find("specials"); sit != mio.end() && sit->second.is<picojson::array>())
						{
							const auto& sarr = sit->second.get<picojson::array>();
							for (size_t si = 0u; si < 4u && si < sarr.size(); ++si)
							{
								if (sarr[si].is<double>())
									dst.customSpecials[si] = static_cast<uint8_t>(SafeIntFromDouble(sarr[si].get<double>(), 0, 2, 0));
							}
						}
					}
				}
			}
		}

		// Reconcile effective handicap policy & per-slot handicapIdx cleanly across 4xM (3f buffer,
		// Auto L-Cancel, Turbo), Room custom caps, Vanilla 0%, and legacy minimal S4SH streams.
		uint16_t maxSlotHandicapPct = 0u;
		for (auto& ps : outSetup.players)
		{
			if (!ps.active)
				continue;
			if (hasMetaHandicapMode && metaHandicapMode == 0u)
			{
				ps.handicapIdx = 0u;
			}
			else if (hasMetaHandicapMode && metaHandicapMode == 2u && metaMaxHandicapPct > 0u)
			{
				ps.handicapIdx = smash4_online::guest_layout::clamp_handicap_idx(ps.handicapIdx, metaMaxHandicapPct);
			}
			maxSlotHandicapPct = std::max<uint16_t>(
				maxSlotHandicapPct,
				smash4_online::guest_layout::handicap_damage_for_idx(ps.handicapIdx));
		}
		if (hasMetaHandicapMode && metaHandicapMode == 0u)
		{
			ruleOverrides.handicapPct = 0u;
		}
		else
		{
			const uint16_t observedPct = std::max<uint16_t>(metaHandicapPct, maxSlotHandicapPct);
			if (observedPct > 0u)
			{
				ruleOverrides.handicapPct = (hasMetaHandicapMode && metaHandicapMode == 2u && metaMaxHandicapPct > 0u)
					? std::min<uint16_t>(observedPct, metaMaxHandicapPct)
					: std::min<uint16_t>(observedPct, 300u);
			}
			else if (hasMetaHandicapMode && metaHandicapMode == 2u && metaMaxHandicapPct > 0u)
			{
				ruleOverrides.handicapPct = std::min<uint16_t>(metaMaxHandicapPct, 300u);
			}
			else
			{
				ruleOverrides.handicapPct = 0u;
			}
		}

		if (outRuleOverrides)
			*outRuleOverrides = ruleOverrides;

		return true;
	}

	GameCube::PadStatus Smash4PadToGcStatus(const wiiunet::smash4::Smash4Pad& pad) noexcept
	{
		GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
		gc.buttons = static_cast<uint16_t>(pad.buttons & 0x0FFFu);
		gc.stickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(pad.sx) + 128, 0, 255));
		gc.stickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(pad.sy) + 128, 0, 255));
		gc.cStickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(pad.cx) + 128, 0, 255));
		gc.cStickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(pad.cy) + 128, 0, 255));
		gc.triggerL = pad.tl;
		gc.triggerR = pad.tr;
		return gc;
	}

	void InitFromLaunchSettings()
	{
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		const auto specOpt = LaunchSettings::GetSpectateFile();
		if (!specOpt.has_value() || specOpt->empty())
			return;
		InitWithCommPathForTest(*specOpt);
#endif
	}

	void InitWithCommPathForTest(const fs::path& commPath)
	{
		std::lock_guard lk(g_sp.mtx);
		g_sp.enabled = true;
		g_sp.mode = SpectateMode::kStandaloneCli;
		g_sp.commPath = commPath;
		g_sp.runId = MakeProcessRunId();
		g_sp.comm = {};
		g_sp.hasComm = false;
		g_sp.lastCommHash = 0u;
		g_sp.lastCommPollMs = 0u;
		g_sp.multiviewEnabled = false;
		g_sp.windowPlacementPath.clear();
		g_sp.lastWindowFileHash = 0u;
		g_sp.hasWindowPlacement = false;
		g_sp.lastWindowPlacement = {};
		g_sp.lastAppliedRaise = 0u;
		g_sp.multiviewRequestSeq = 0u;
		g_sp.multiviewRequestAction.clear();
		if (const char* mvEnv = std::getenv("FORGLORY_MULTIVIEW_CELL"); mvEnv && mvEnv[0] != '\0')
		{
			g_sp.multiviewEnabled = true;
			if (const char* wpEnv = std::getenv("FORGLORY_WINDOW_PLACEMENT_FILE"); wpEnv && wpEnv[0] != '\0')
				g_sp.windowPlacementPath = fs::path(wpEnv);
			else if (!commPath.empty())
				g_sp.windowPlacementPath = fs::path(commPath.string() + ".window.json");
		}
		g_multiviewAtomic.store(g_sp.multiviewEnabled, std::memory_order_release);
		g_multiviewZoomedAtomic.store(false, std::memory_order_release);
		g_sp.roomWatchCode.clear();
		g_sp.roomWatchStreamId.clear();
		g_sp.rwGames.clear();
		g_sp.rwBytesFed = 0ull;
		g_sp.rwStreamOver = false;
		g_sp.rwFatalError = false;
		g_sp.rwErrorMessage.clear();
		g_sp.rwExitPending = false;
		g_sp.rwExitNotice.clear();
		g_sp.rwHasLeftCss = false;
		g_sp.activeQueueIndex = 0u;
		g_sp.activeFilePath.clear();
		g_sp.activeFileOffset = 0u;
		g_sp.activeGameNumber = 1u;
		g_sp.baseSnapshotReady = false;
		g_sp.hasLaunchedAnyBaseGame = false;
		g_sp.matchLaunchedForCurrentFile = false;
		g_sp.matchSimStarted = false;
		g_sp.dlcStageStandby = false;
		g_sp.dlcStageColdBlocked = false;
		g_sp.dlcStandbyStageId = 0u;
		g_sp.dlcColdBlockError.clear();
		g_sp.bootCssDispatched = false;
		g_sp.forceCatchUp = false;
		g_sp.userDroppedCatchUp = false;
		g_sp.exitRequested = false;
		g_sp.closeTriggered = false;
		g_sp.endCountdown = {};
		g_sp.waitingExplainer = {};
		g_sp.catchupProgress = {};
		g_sp.statusDirty = true;
		g_sp.lastStatusWriteMs = 0u;
		g_sp.lastWrittenStatusState.clear();
		g_sp.hasActiveStep = false;
		g_sp.activeFrameIndex = -1;
		g_sp.activePortsMask = 0u;
		g_sp.activeGcMask = 0u;
		g_sp.denseSlotCount = 0u;
		g_sp.activeRawPads.fill({});
		g_sp.activeGcPads.fill(GameCube::PadStatus::Neutral());
		g_sp.prevVpadHold.fill(0u);
		g_sp.activeVpadHold.fill(0u);
		g_sp.activeVpadTrig.fill(0u);
		g_sp.activeVpadRelease.fill(0u);
		g_sp.catchupFrameCounter = 0u;
		g_sp.wasBuffering = false;
		g_sp.wasFastForward = false;
		g_sp.lastPacing = {};
		g_sp.overlay = {};
		g_sp.overlay.active = true;
		g_sp.overlay.phase = UiPillPhase::kLoading;
		g_sp.chat = {};
		g_sp.chatOutbox.clear();
		g_sp.nextOutboxSeq = 1u;
		g_sp.lastChatFileHash = 0u;
		g_sp.lastSpecListFileHash = 0u;

		auto jcfg = smash4_online::SpectateJitterConfig::from_target_buffer(
			smash4_online::kSpectateDefaultLiveBufferFrames);
		jcfg.catchup_present_stride = smash4_online::kSpectateCatchupPresentStride;
		g_sp.client.configure(jcfg);
		g_sp.client.start();

		g_shutdownRequestedAtomic.store(false, std::memory_order_release);
		g_enabledAtomic.store(true, std::memory_order_release);
		g_modeAtomic.store(static_cast<uint8_t>(SpectateMode::kStandaloneCli), std::memory_order_release);
		g_roomWatchExitPendingAtomic.store(false, std::memory_order_release);
		g_activeMatchPlaybackAtomic.store(false, std::memory_order_release);
		g_muteAudioCatchupAtomic.store(false, std::memory_order_release);
		g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
		// Suppress Title / Main Menu / CSS / stage-load SFX and BGM throughout spectate cold boot.
		// Unmuted strictly once live 1x match gameplay begins (preserving SoundSettingsPlugin).
		g_hostAudioMute.SetMuted(true);
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		cemuLog_log(LogType::Force, "[Smash4Spectate] Live spectate mode armed (comm='{}')", commPath.string());
#endif
	}

	void CancelWaitsForShutdown() noexcept
	{
		g_shutdownRequestedAtomic.store(true, std::memory_order_release);
		g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
		g_muteAudioCatchupAtomic.store(false, std::memory_order_release);
		{
			std::lock_guard lk(g_sp.mtx);
			g_sp.exitRequested = true;
			g_hostAudioMute.SetMuted(false);
		}
		g_sp.bufferWaitCv.notify_all();
	}

	void RegisterBufferingRepaintCallback(BufferingRepaintCallback cb) noexcept
	{
		g_bufferingRepaintCb.store(cb, std::memory_order_release);
	}

	void RegisterRoomWatchPumpCallback(RoomWatchPumpCallback cb) noexcept
	{
		g_roomWatchPumpCb.store(cb, std::memory_order_release);
	}

	void Shutdown()
	{
		g_shutdownRequestedAtomic.store(true, std::memory_order_release);
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		ForGloryOnline::CoreBackend::StopRoomWatchStream();
#endif
		{
			std::lock_guard lk(g_sp.mtx);
			g_hostAudioMute.SetMuted(false);
			g_sp.enabled = false;
			g_sp.mode = SpectateMode::kNone;
			g_sp.roomWatchCode.clear();
			g_sp.roomWatchStreamId.clear();
			g_sp.rwGames.clear();
			g_sp.rwBytesFed = 0ull;
			g_sp.rwStreamOver = false;
			g_sp.rwFatalError = false;
			g_sp.rwErrorMessage.clear();
			g_sp.rwExitPending = false;
			g_sp.rwExitNotice.clear();
			g_sp.rwHasLeftCss = false;
			g_sp.baseSnapshotReady = false;
			g_sp.hasLaunchedAnyBaseGame = false;
			g_sp.dlcStageStandby = false;
			g_sp.dlcStageColdBlocked = false;
			g_sp.dlcStandbyStageId = 0u;
			g_sp.multiviewEnabled = false;
			g_sp.windowPlacementPath.clear();
			g_sp.hasWindowPlacement = false;
			g_sp.multiviewRequestSeq = 0u;
			g_sp.multiviewRequestAction.clear();
			g_multiviewAtomic.store(false, std::memory_order_release);
			g_multiviewZoomedAtomic.store(false, std::memory_order_release);
			g_sp.dlcColdBlockError.clear();
			g_sp.hasActiveStep = false;
			g_sp.activeFrameIndex = -1;
			g_sp.lastVerifiedCrcFrame = -1;
			g_sp.desyncLoggedForCurrentGame = false;
			g_sp.activeStageId = 0u;
			g_sp.activeStageForm = 0u;
			g_sp.activeHandicapPct = 0u;
			g_sp.activeHandicapIdxs.fill(0u);
			g_sp.wasBuffering = false;
			g_sp.wasFastForward = false;
			g_sp.lastPacing = {};
			g_sp.client.reset();
			g_sp.overlay = {};
			g_sp.chat = {};
			g_sp.chatOutbox.clear();
			g_enabledAtomic.store(false, std::memory_order_release);
			g_modeAtomic.store(static_cast<uint8_t>(SpectateMode::kNone), std::memory_order_release);
			g_roomWatchExitPendingAtomic.store(false, std::memory_order_release);
			g_activeMatchPlaybackAtomic.store(false, std::memory_order_release);
			g_muteAudioCatchupAtomic.store(false, std::memory_order_release);
			g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
		}
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		{
			std::lock_guard slk(Smash4Online::Detail::g_mtx);
			Smash4Online::Detail::g_replayRuleOverrides = {};
		}
		Rollback::SetSpectatePlayback(false, 0u, 0u, {});
#endif
		g_sp.bufferWaitCv.notify_all();
	}

	bool IsEnabled() noexcept
	{
		return g_enabledAtomic.load(std::memory_order_acquire);
	}

	bool IsStandaloneCliMode() noexcept
	{
		return static_cast<SpectateMode>(g_modeAtomic.load(std::memory_order_acquire)) == SpectateMode::kStandaloneCli;
	}

	bool IsRoomWatchMode() noexcept
	{
		return static_cast<SpectateMode>(g_modeAtomic.load(std::memory_order_acquire)) == SpectateMode::kInProcessRoomWatch;
	}

	bool IsMultiviewMode() noexcept
	{
		return g_enabledAtomic.load(std::memory_order_acquire) &&
		       g_multiviewAtomic.load(std::memory_order_acquire);
	}

	bool IsMultiviewZoomed() noexcept
	{
		return g_multiviewZoomedAtomic.load(std::memory_order_acquire);
	}

	bool PollAndConsumeMultiviewWindowPlacement(MultiviewWindowPlacement& out, bool& outShouldRaise)
	{
		out = {};
		outShouldRaise = false;
		if (!IsMultiviewMode())
			return false;
		std::lock_guard lk(g_sp.mtx);
		if (!g_sp.enabled || !g_sp.multiviewEnabled || g_sp.windowPlacementPath.empty())
			return false;
		std::string raw;
		if (!ReadFileBounded(g_sp.windowPlacementPath, 16u * 1024u, raw))
			return false;
		const uint64_t h = Fnv1a64(raw);
		if (g_sp.hasWindowPlacement && h == g_sp.lastWindowFileHash)
			return false;
		MultiviewWindowPlacement parsed{};
		if (!ParseMultiviewWindowJson(raw, parsed) || !parsed.multiview)
			return false;
		g_sp.lastWindowFileHash = h;
		outShouldRaise = !g_sp.hasWindowPlacement || (parsed.raise != g_sp.lastAppliedRaise);
		g_sp.lastAppliedRaise = parsed.raise;
		g_sp.hasWindowPlacement = true;
		g_sp.lastWindowPlacement = parsed;
		g_sp.overlay.multiview = true;
		g_sp.overlay.multiviewZoomed = parsed.zoomed;
		g_multiviewZoomedAtomic.store(parsed.zoomed, std::memory_order_release);
		out = parsed;
		return true;
	}

	void RequestMultiviewAction(const char* action)
	{
		if (!action || action[0] == '\0')
			return;
		std::lock_guard lk(g_sp.mtx);
		if (!g_sp.enabled)
			return;
		const std::string_view act(action);
		if (act != "zoom" && act != "unzoom" && act != "close")
			return;
		g_sp.multiviewRequestSeq += 1u;
		g_sp.multiviewRequestAction = std::string(act);
		if (act == "zoom")
		{
			g_sp.overlay.multiviewZoomed = true;
			g_multiviewZoomedAtomic.store(true, std::memory_order_release);
		}
		else if (act == "unzoom")
		{
			g_sp.overlay.multiviewZoomed = false;
			g_multiviewZoomedAtomic.store(false, std::memory_order_release);
		}
		g_sp.statusDirty = true;
		WriteStatusJsonLocked(true);
	}

	bool IsActiveMatchPlayback() noexcept
	{
		return g_activeMatchPlaybackAtomic.load(std::memory_order_acquire);
	}

	namespace
	{
		bool ArmRoomWatchStateLocked(const std::string& roomCode, const std::string& streamId)
		{
			if (roomCode.empty() || streamId.empty())
				return false;
			if (g_sp.enabled && g_sp.mode == SpectateMode::kStandaloneCli)
				return false;
			g_sp.enabled = true;
			g_sp.mode = SpectateMode::kInProcessRoomWatch;
			g_sp.commPath.clear();
			g_sp.comm = {};
			g_sp.hasComm = false;
			g_sp.roomWatchCode = roomCode;
			g_sp.roomWatchStreamId = streamId;
			g_sp.rwGames.clear();
			g_sp.rwBytesFed = 0ull;
			g_sp.rwStreamOver = false;
			g_sp.rwFatalError = false;
			g_sp.rwErrorMessage.clear();
			g_sp.rwExitPending = false;
			g_sp.rwExitNotice.clear();
			g_sp.rwHasLeftCss = false;
			g_sp.rwInRoom = true;
			g_sp.rwLocalSittingOut = true;
			g_sp.rwLocalWatching = true;
			g_sp.rwLocalInGame = false;
			g_sp.rwAnyPeerInGame = true;
			g_sp.activeQueueIndex = 0u;
			g_sp.activeFilePath.clear();
			g_sp.activeFileOffset = 0u;
			g_sp.activeGameNumber = 1u;
			g_sp.baseSnapshotReady = true;
			g_sp.hasLaunchedAnyBaseGame = false;
			g_sp.matchLaunchedForCurrentFile = false;
			g_sp.matchSimStarted = false;
			g_sp.dlcStageStandby = false;
			g_sp.dlcStageColdBlocked = false;
			g_sp.dlcStandbyStageId = 0u;
			g_sp.multiviewEnabled = false;
			g_sp.windowPlacementPath.clear();
			g_sp.hasWindowPlacement = false;
			g_sp.multiviewRequestSeq = 0u;
			g_sp.multiviewRequestAction.clear();
			g_multiviewAtomic.store(false, std::memory_order_release);
			g_multiviewZoomedAtomic.store(false, std::memory_order_release);
			g_sp.dlcColdBlockError.clear();
			g_sp.bootCssDispatched = true;
			g_sp.forceCatchUp = false;
			g_sp.userDroppedCatchUp = false;
			g_sp.exitRequested = false;
			g_sp.closeTriggered = false;
			g_sp.endCountdown = {};
			g_sp.waitingExplainer = {};
			g_sp.catchupProgress = {};
			g_sp.statusDirty = true;
			g_sp.hasActiveStep = false;
			g_sp.activeFrameIndex = -1;
			g_sp.activePortsMask = 0u;
			g_sp.activeGcMask = 0u;
			g_sp.denseSlotCount = 0u;
			g_sp.activeRawPads.fill({});
			g_sp.activeGcPads.fill(GameCube::PadStatus::Neutral());
			g_sp.prevVpadHold.fill(0u);
			g_sp.activeVpadHold.fill(0u);
			g_sp.activeVpadTrig.fill(0u);
			g_sp.activeVpadRelease.fill(0u);
			g_sp.catchupFrameCounter = 0u;
			g_sp.wasBuffering = false;
			g_sp.wasFastForward = false;
			g_sp.lastPacing = {};
			g_sp.overlay = {};
			g_sp.overlay.active = true;
			g_sp.overlay.isRoomWatch = true;
			g_sp.overlay.roomCode = roomCode;
			g_sp.overlay.phase = UiPillPhase::kLoading;
			g_sp.chat = {};
			g_sp.chatOutbox.clear();

			auto jcfg = smash4_online::SpectateJitterConfig::from_target_buffer(
				smash4_online::kSpectateDefaultLiveBufferFrames);
			jcfg.catchup_present_stride = smash4_online::kSpectateCatchupPresentStride;
			g_sp.client.configure(jcfg);
			g_sp.client.set_expected_manifest({}, false);
			g_sp.client.start();

			g_shutdownRequestedAtomic.store(false, std::memory_order_release);
			g_enabledAtomic.store(true, std::memory_order_release);
			g_modeAtomic.store(static_cast<uint8_t>(SpectateMode::kInProcessRoomWatch), std::memory_order_release);
			g_roomWatchExitPendingAtomic.store(false, std::memory_order_release);
			g_activeMatchPlaybackAtomic.store(false, std::memory_order_release);
			g_muteAudioCatchupAtomic.store(false, std::memory_order_release);
			g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
			g_hostAudioMute.SetMuted(false);
			return true;
		}
	} // namespace

	bool StartRoomWatchForTest(const std::string& roomCode, const std::string& streamId)
	{
		std::lock_guard lk(g_sp.mtx);
		return ArmRoomWatchStateLocked(roomCode, streamId);
	}

	bool StartRoomWatch(const std::string& roomCode, const std::string& streamId)
	{
		{
			std::lock_guard lk(g_sp.mtx);
			if (!ArmRoomWatchStateLocked(roomCode, streamId))
				return false;
		}
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		ForGloryOnline::CoreBackend::RoomWatchStreamCallbacks cbs{};
		cbs.onEvent = [](const smash4_online::SpectateSseEvent& ev) {
			OnRoomWatchSseEvent(ev);
		};
		cbs.onError = [](uint32_t status, const std::string& err, bool fatal) {
			OnRoomWatchStreamError(status, err, fatal);
		};
		cbs.onClosed = []() {
			{
				std::lock_guard lk(g_sp.mtx);
				if (IsRoomWatchLocked() && g_sp.enabled && !g_sp.rwStreamOver && !g_sp.rwFatalError)
				{
					g_sp.rwStreamOver = true;
					EvaluateAndArmRoomWatchExitLocked();
				}
			}
			g_sp.bufferWaitCv.notify_all();
		};
		if (!ForGloryOnline::CoreBackend::StartRoomWatchStream(roomCode, streamId, std::move(cbs)))
		{
			StopRoomWatch();
			return false;
		}
		cemuLog_log(LogType::Force, "[Smash4Spectate] In-process RoomWatch started (room='{}', stream='{}')",
			roomCode, streamId);
#endif
		return true;
	}

	void StopRoomWatch()
	{
		if (!IsRoomWatchMode())
			return;
		{
			std::lock_guard lk(g_sp.mtx);
			g_sp.exitRequested = true;
			g_sp.rwExitPending = false;
			g_roomWatchExitPendingAtomic.store(false, std::memory_order_release);
		}
		g_sp.bufferWaitCv.notify_all();
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		ForGloryOnline::CoreBackend::StopRoomWatchStream();
#endif
		{
			std::lock_guard lk(g_sp.mtx);
			if (!IsRoomWatchLocked())
				return;
			g_hostAudioMute.SetMuted(false);
			g_sp.enabled = false;
			g_sp.mode = SpectateMode::kNone;
			g_sp.roomWatchCode.clear();
			g_sp.roomWatchStreamId.clear();
			g_sp.rwGames.clear();
			g_sp.rwBytesFed = 0ull;
			g_sp.rwStreamOver = false;
			g_sp.rwFatalError = false;
			g_sp.rwErrorMessage.clear();
			g_sp.rwExitPending = false;
			g_sp.rwExitNotice.clear();
			g_sp.rwHasLeftCss = false;
			g_sp.matchLaunchedForCurrentFile = false;
			g_sp.hasLaunchedAnyBaseGame = false;
			g_sp.matchSimStarted = false;
			g_sp.dlcStageStandby = false;
			g_sp.dlcStageColdBlocked = false;
			g_sp.dlcStandbyStageId = 0u;
			g_sp.multiviewEnabled = false;
			g_sp.windowPlacementPath.clear();
			g_sp.hasWindowPlacement = false;
			g_sp.multiviewRequestSeq = 0u;
			g_sp.multiviewRequestAction.clear();
			g_multiviewAtomic.store(false, std::memory_order_release);
			g_multiviewZoomedAtomic.store(false, std::memory_order_release);
			g_sp.dlcColdBlockError.clear();
			g_sp.hasActiveStep = false;
			g_sp.activeFrameIndex = -1;
			g_sp.wasBuffering = false;
			g_sp.wasFastForward = false;
			g_sp.lastPacing = {};
			g_sp.client.reset();
			g_sp.overlay = {};
			g_enabledAtomic.store(false, std::memory_order_release);
			g_modeAtomic.store(static_cast<uint8_t>(SpectateMode::kNone), std::memory_order_release);
			g_roomWatchExitPendingAtomic.store(false, std::memory_order_release);
			g_activeMatchPlaybackAtomic.store(false, std::memory_order_release);
			g_muteAudioCatchupAtomic.store(false, std::memory_order_release);
			g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
		}
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		Rollback::SetSpectatePlayback(false, 0u, 0u, {});
#endif
		g_sp.bufferWaitCv.notify_all();
	}

	bool ConsumePendingRoomWatchExit(std::string* outNotice) noexcept
	{
		if (!g_roomWatchExitPendingAtomic.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(g_sp.mtx);
		if (!IsRoomWatchLocked() || !g_sp.rwExitPending)
		{
			g_roomWatchExitPendingAtomic.store(false, std::memory_order_release);
			return false;
		}
		g_sp.rwExitPending = false;
		g_roomWatchExitPendingAtomic.store(false, std::memory_order_release);
		if (outNotice)
			*outNotice = g_sp.rwExitNotice;
		return true;
	}

	bool HasRoomWatchLeftCss() noexcept
	{
		std::lock_guard lk(g_sp.mtx);
		return IsRoomWatchLocked() && g_sp.rwHasLeftCss;
	}

	void NotifyRoomWatchRoomState(bool inRoom,
	                              bool localSittingOut,
	                              bool localWatching,
	                              bool localInGame,
	                              bool anyPeerInGame)
	{
		if (!IsRoomWatchMode())
			return;
		bool wake = false;
		{
			std::lock_guard lk(g_sp.mtx);
			if (!IsRoomWatchLocked() || !g_sp.enabled)
				return;
			g_sp.rwInRoom = inRoom;
			g_sp.rwLocalSittingOut = localSittingOut;
			g_sp.rwLocalWatching = localWatching;
			g_sp.rwLocalInGame = localInGame;
			g_sp.rwAnyPeerInGame = anyPeerInGame;
			const bool wasExit = g_sp.rwExitPending;
			EvaluateAndArmRoomWatchExitLocked();
			wake = (!wasExit && g_sp.rwExitPending) || !inRoom || !anyPeerInGame;
		}
		if (wake)
			g_sp.bufferWaitCv.notify_all();
	}

	void OnRoomWatchGuestMatchExit(bool reachedCss) noexcept
	{
		if (!IsRoomWatchMode())
			return;
		bool wake = false;
		{
			std::lock_guard lk(g_sp.mtx);
			if (!IsRoomWatchLocked() || !g_sp.enabled)
				return;
			g_sp.matchSimStarted = false;
			g_activeMatchPlaybackAtomic.store(false, std::memory_order_release);
			const bool hasNext = (g_sp.activeQueueIndex + 1u) < g_sp.rwGames.size();
			if (hasNext)
			{
				// Next Bo3 game is already queued: let the next OnFrameBoundary advance cleanly.
				wake = true;
			}
			else if (reachedCss || g_sp.rwStreamOver || g_sp.rwFatalError ||
			         !g_sp.rwInRoom || !g_sp.rwAnyPeerInGame || g_sp.exitRequested)
			{
				// Guest exited back to CSS (or stream/room already ended) with no next game queued:
				// arm clean RoomWatch exit immediately so StopRoomWatch() + RoomSetWatching(false)
				// run and CSS input can never deadlock with IsRoomWatchMode()==true.
				g_sp.rwExitPending = true;
				g_roomWatchExitPendingAtomic.store(true, std::memory_order_release);
				wake = true;
			}
			else
			{
				EvaluateAndArmRoomWatchExitLocked();
				wake = g_sp.rwExitPending;
			}
		}
		if (wake)
			g_sp.bufferWaitCv.notify_all();
	}

	void OnRoomWatchSseEvent(const smash4_online::SpectateSseEvent& ev)
	{
		if (!IsRoomWatchMode())
			return;
		{
			std::lock_guard lk(g_sp.mtx);
			if (!IsRoomWatchLocked() || !g_sp.enabled)
				return;
			switch (ev.kind)
			{
			case smash4_online::SpectateSseEventKind::kGame:
			{
				const uint32_t gnum = std::max<uint32_t>(1u, ev.game_number);
				// Deduplicate reconnect replay of an already-queued game header if game_number matches
				// an existing queued/active game buffer.
				RoomWatchGameBuffer* target = nullptr;
				for (auto& gb : g_sp.rwGames)
				{
					if (gb.gameNumber == gnum)
					{
						target = &gb;
						break;
					}
				}
				if (!target)
				{
					if (g_sp.rwGames.size() >= kMaxRoomWatchQueuedGames)
					{
						if (g_sp.activeQueueIndex > 0u)
						{
							g_sp.rwGames.erase(g_sp.rwGames.begin());
							--g_sp.activeQueueIndex;
						}
						else
						{
							break; // Bounded queue cap reached
						}
					}
					RoomWatchGameBuffer nb{};
					nb.gameNumber = gnum;
					if (!ev.data_bytes.empty())
					{
						if (ev.data_bytes.size() <= kMaxRoomWatchBufferedBytesPerGame)
						{
							nb.bufferedBytes += ev.data_bytes.size();
							nb.chunks.push_back(ev.data_bytes);
						}
						else
						{
							nb.cut = true;
						}
					}
					g_sp.rwGames.push_back(std::move(nb));
				}
				break;
			}
			case smash4_online::SpectateSseEventKind::kChunk:
			case smash4_online::SpectateSseEventKind::kEnd:
			{
				if (ev.data_bytes.empty())
					break;
				RoomWatchGameBuffer* target = nullptr;
				if (ev.game_number > 0u)
				{
					// Strict per-game routing: NEVER mix chunks from an unqueued/dropped game_number
					// into a different game's buffer (rwGames.back()).
					for (auto& gb : g_sp.rwGames)
					{
						if (gb.gameNumber == ev.game_number)
						{
							target = &gb;
							break;
						}
					}
				}
				else if (!g_sp.rwGames.empty())
				{
					target = &g_sp.rwGames.back();
				}
				if (!target || target->cut)
					break;
				if (ev.kind == smash4_online::SpectateSseEventKind::kChunk && ev.has_chunk_seq)
				{
					// Deduplicate SSE reconnect replays so duplicate chunks never corrupt SpectateClient.
					if (target->hasLastChunkSeq && ev.chunk_seq <= target->lastChunkSeq)
						break;
				}
				if (ev.kind == smash4_online::SpectateSseEventKind::kEnd && target->hasEndChunk)
					break;
				if ((target->bufferedBytes + ev.data_bytes.size()) > kMaxRoomWatchBufferedBytesPerGame)
				{
					// Fail closed on per-game buffer overflow: mark cut instead of silently creating a frame hole.
					target->cut = true;
					break;
				}
				if (ev.kind == smash4_online::SpectateSseEventKind::kChunk && ev.has_chunk_seq)
				{
					target->hasLastChunkSeq = true;
					target->lastChunkSeq = ev.chunk_seq;
				}
				else if (ev.kind == smash4_online::SpectateSseEventKind::kEnd)
				{
					target->hasEndChunk = true;
				}
				target->bufferedBytes += ev.data_bytes.size();
				target->chunks.push_back(ev.data_bytes);
				break;
			}
			case smash4_online::SpectateSseEventKind::kBad:
			{
				for (auto& gb : g_sp.rwGames)
				{
					if (ev.game_number == 0u || gb.gameNumber == ev.game_number)
						gb.cut = true;
				}
				break;
			}
			case smash4_online::SpectateSseEventKind::kOver:
			{
				g_sp.rwStreamOver = true;
				EvaluateAndArmRoomWatchExitLocked();
				break;
			}
			default:
				break;
			}
		}
		g_sp.bufferWaitCv.notify_all();
	}

	void OnRoomWatchStreamError(uint32_t /*httpStatus*/, const std::string& errorMsg, bool fatal)
	{
		if (!IsRoomWatchMode())
			return;
		{
			std::lock_guard lk(g_sp.mtx);
			if (!IsRoomWatchLocked() || !g_sp.enabled)
				return;
			if (fatal)
			{
				g_sp.rwFatalError = true;
				g_sp.rwErrorMessage = errorMsg.empty() ? "Room Watch connection lost." : errorMsg;
				EvaluateAndArmRoomWatchExitLocked();
			}
		}
		g_sp.bufferWaitCv.notify_all();
	}

	bool ShouldMuteAudioForCatchup() noexcept
	{
		return g_muteAudioCatchupAtomic.load(std::memory_order_acquire);
	}

	bool ShouldSkipPresentForCatchup() noexcept
	{
		return g_skipPresentCatchupAtomic.load(std::memory_order_acquire);
	}

	void OnMatchSimStarted() noexcept
	{
		if (!IsEnabled())
			return;
		bool needDisengage = false;
		bool needCloseApp = false;
		try
		{
			{
				std::unique_lock lk(g_sp.mtx);
				g_sp.matchSimStarted = true;
				g_sp.statusDirty = true;
				g_activeMatchPlaybackAtomic.store(true, std::memory_order_release);

				// Latch recorded Frame 0 immediately upon BattleScene::OnSimStart so guest Frame 0
				// receives recorded Frame 0 instead of Neutral() (+1 frame shift). Subsequent frames
				// (Frame 1, 2, ...) advance on each post-frame OnFrameBoundary().
				if (g_sp.matchLaunchedForCurrentFile && !g_sp.hasActiveStep)
				{
					TailOrDrainActiveStreamLocked();
					smash4_online::SpectateLiveEdgeDecision dec{};
#if defined(CEMU_SPECTATE_HEADLESS_TEST)
					constexpr bool kAllowBufferWait = false;
#else
					constexpr bool kAllowBufferWait = true;
#endif
					StepPlaybackFrameLocked(lk, kAllowBufferWait, needDisengage, dec);
					UpdateOverlaySnapshotLocked(dec);

					if (IsRoomWatchLocked())
					{
						EvaluateAndArmRoomWatchExitLocked();
					}
					else
					{
						const bool hasNextQueued = (g_sp.activeQueueIndex + 1u) < g_sp.comm.queue.size();
						const bool streamFinished =
							g_sp.overlay.phase == UiPillPhase::kEnded &&
							g_sp.comm.streamOver &&
							!hasNextQueued;
						const bool countdownDoneForClose =
							streamFinished && g_sp.comm.closeOnEnd && !g_sp.comm.autoPlay && g_sp.endCountdown.expired;
						if ((g_sp.exitRequested || countdownDoneForClose) &&
						    !g_sp.closeTriggered &&
						    !g_shutdownRequestedAtomic.load(std::memory_order_acquire))
						{
							g_sp.closeTriggered = true;
							g_sp.statusDirty = true;
							needCloseApp = true;
						}
						WriteStatusJsonLocked(needCloseApp);
					}
				}
			}
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
			if (needDisengage)
			{
				g_hostAudioMute.SetMuted(false);
				// DisengageGameplayMatchRollback clears spectate playback atomically with
				// g_sessionRunning inside ScopedParallelCore2Pause.
				Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
			}
			if (needCloseApp && !g_shutdownRequestedAtomic.load(std::memory_order_acquire))
			{
				g_hostAudioMute.SetMuted(false);
				cemuLog_log(LogType::Force, "[Smash4Spectate] Stream ended during Frame-0 buffer wait -> requesting clean Cemu close");
				(void)ForGloryOnline::CoreBackend::RequestCleanClose();
			}
#else
			(void)needDisengage;
			(void)needCloseApp;
#endif
		}
		catch (...)
		{
		}
	}

	int32_t GetActiveStepFrameIndex() noexcept
	{
		std::lock_guard lk(g_sp.mtx);
		return g_sp.hasActiveStep ? g_sp.activeFrameIndex : -1;
	}

	void OnFrameBoundary(int32_t& coreIndex)
	{
		(void)coreIndex;
#if defined(CEMU_SPECTATE_HEADLESS_TEST)
		return;
#else
		if (!IsEnabled())
			return;

		// Before BaseSnapshot is captured, fast-boot straight to CSS (bypassing Online menu)
		// in standalone CLI --spectate mode only (in-process RoomWatch starts from Room CSS).
		if (!Rollback::HasBaseSnapshot())
		{
			if (!IsStandaloneCliMode())
				return;
			g_hostAudioMute.SetMuted(true);
			if (!Smash4Online::Detail::g_bootJoinCurtainActive.load(std::memory_order_acquire) &&
			    !Smash4Online::Detail::g_inMeleeScene.load(std::memory_order_acquire))
			{
				Smash4Online::Detail::ArmBootJoinCurtain("Loading Live Match...");
			}
			const std::string curScene = Smash4Online::GetCurrentSceneName();
			bool menuReadyForCss = false;
			{
				std::lock_guard slk(Smash4Online::Detail::g_mtx);
				menuReadyForCss = (Smash4Online::Detail::g_sceneMgrThis >= 0x01000000u) &&
				                  (curScene == "MenuButtonSequenceScene");
			}
			menuReadyForCss = menuReadyForCss &&
			                  !Smash4Online::Detail::g_pendingMenuSeqToCss.load(std::memory_order_acquire) &&
			                  !Smash4Online::Detail::g_pendingMenuViewExit.load(std::memory_order_acquire);

			bool dispatchBootCss = false;
			{
				std::lock_guard lk(g_sp.mtx);
				g_sp.baseSnapshotReady = false;
				if (!g_sp.bootCssDispatched && menuReadyForCss)
				{
					g_sp.bootCssDispatched = true;
					dispatchBootCss = true;
				}
				bool dummyDisengage = false;
				(void)PollCommJsonLocked(false, dummyDisengage);
				TailActiveSm4LiveLocked();
				PollChatFilesLocked(false);
				const auto dec = g_sp.client.evaluate_live_edge();
				UpdateOverlaySnapshotLocked(dec);
				WriteStatusJsonLocked(false);
			}
			if (dispatchBootCss)
			{
				Smash4Online::Detail::DispatchPlaybackColdBootToCss("Loading Live Match...");
				cemuLog_log(LogType::Force, "[Smash4Spectate] CLI --spectate boot: transitioning MenuButtonSequenceScene -> MeleeLocalSequenceScene for BaseSnapshot");
			}
			return;
		}

		bool needDisengage = false;
		bool needLaunch = false;
		bool needCloseApp = false;
		Smash4Online::MatchSetup launchSetup{};
		Smash4Online::ReplayRuleOverrides launchRuleOverrides{};
		uint8_t launchPortsMask = 0u;
		uint8_t launchGcMask = 0u;

		{
			std::unique_lock lk(g_sp.mtx);
			g_sp.baseSnapshotReady = true;
			const bool isRw = IsRoomWatchLocked();
			if (!isRw)
			{
				bool commDisengage = false;
				(void)PollCommJsonLocked(false, commDisengage);
				if (commDisengage)
					needDisengage = true;
			}
			TailOrDrainActiveStreamLocked();
			if (!isRw)
				PollChatFilesLocked(false);

			const size_t maxAdvances = ActiveQueueCountLocked();
			for (size_t adv = 0u; adv < maxAdvances; ++adv)
			{
				bool nextGameDisengage = false;
				if (!AdvanceToNextQueuedGameIfReadyLocked(nextGameDisengage))
					break;
				if (nextGameDisengage)
					needDisengage = true;
				TailOrDrainActiveStreamLocked();
			}

			// Launch immediately into BattleScene once S4SH header arrives for current game,
			// EXCEPT when the incoming stage is an unowned paid DLC stage (48..55):
			//   - Standalone --spectate cold launch: fail closed with clear error and close cleanly.
			//   - Mid-set transition OR In-Process RoomWatch (cold or mid-set): hold calmly in
			//     DLC-stage standby (never load stage, never close Cemu in RoomWatch), keep listening
			//     for next base-stage game, and auto-resume if a later game returns to a base stage!
			if (!g_sp.matchLaunchedForCurrentFile &&
			    !g_sp.dlcStageStandby &&
			    !g_sp.dlcStageColdBlocked &&
			    !g_sp.rwExitPending &&
			    !g_sp.rwFatalError &&
			    g_sp.client.is_header_armed())
			{
				const uint16_t incomingStageId = g_sp.client.match_setup().stage_id;
				if (g_sp.client.stream_header().game_number > 0u)
					g_sp.activeGameNumber = g_sp.client.stream_header().game_number;
				const uint8_t unownedMask = ResolveLocalSpectateUnownedDlcStageMask();
				if (Smash4Online::ShouldBlockPlaybackForUnownedDlcStage(incomingStageId, unownedMask))
				{
					g_sp.dlcStandbyStageId = incomingStageId;
					g_sp.statusDirty = true;
					if (isRw)
					{
						g_sp.dlcStageStandby = true;
						ApplyHostAudioMuteLocked(true, /*isBuffering=*/false, /*fastForwardCatchup=*/false, /*gameFinished=*/false);
						cemuLog_log(LogType::Force,
							"[Smash4Spectate] RoomWatch Game {} is on unowned DLC stage {} -> holding in calm DLC-stage standby (never closing Cemu)",
							static_cast<unsigned>(g_sp.activeGameNumber), static_cast<unsigned>(incomingStageId));
					}
					else if (!g_sp.hasLaunchedAnyBaseGame)
					{
						g_hostAudioMute.SetMuted(true);
						g_sp.dlcStageColdBlocked = true;
						g_sp.dlcColdBlockError =
							"This match is currently on a DLC stage. Add your Smash 4 USA DLC folder in Settings to spectate DLC stages.";
						if (!g_sp.closeTriggered && !g_shutdownRequestedAtomic.load(std::memory_order_acquire))
						{
							g_sp.closeTriggered = true;
							needCloseApp = true;
						}
						cemuLog_log(LogType::Force,
							"[Smash4Spectate] Blocked cold-launch live spectate on unowned DLC stage {} (unownedMask=0x{:02x})",
							static_cast<unsigned>(incomingStageId), static_cast<unsigned>(unownedMask));
					}
					else
					{
						g_hostAudioMute.SetMuted(true);
						g_sp.dlcStageStandby = true;
						cemuLog_log(LogType::Force,
							"[Smash4Spectate] Mid-set Game {} moved to unowned DLC stage {} -> entering calm spectator standby (waiting for next base-stage game)",
							static_cast<unsigned>(g_sp.activeGameNumber), static_cast<unsigned>(incomingStageId));
					}
				}
				else if (BuildMatchSetupFromSpectateHeader(
				             g_sp.client.stream_header(),
				             g_sp.client.match_setup(),
				             launchSetup,
				             launchGcMask,
				             &launchRuleOverrides))
				{
					g_sp.matchLaunchedForCurrentFile = true;
					g_sp.hasLaunchedAnyBaseGame = true;
					if (isRw)
						g_sp.rwHasLeftCss = true;
					g_sp.matchSimStarted = false;
					g_sp.dlcStageStandby = false;
					g_sp.dlcStageColdBlocked = false;
					g_sp.lastVerifiedCrcFrame = -1;
					g_sp.desyncLoggedForCurrentGame = false;
					g_sp.activeStageId = launchSetup.stageId;
					g_sp.activeStageForm = launchSetup.stageForm;
					g_sp.activeHandicapPct = launchRuleOverrides.handicapPct;
					for (size_t si = 0u; si < 8u; ++si)
						g_sp.activeHandicapIdxs[si] = launchSetup.players[si].handicapIdx;
					g_sp.activePortsMask = g_sp.client.match_setup().active_player_mask;
					g_sp.activeGcMask = launchGcMask;
					launchPortsMask = g_sp.activePortsMask;
					ArmDenseSlotMapLocked(g_sp.client.match_setup());
					g_sp.statusDirty = true;
					needLaunch = true;
				}
			}

			// Live frame stepping & jitter-buffer pacing once BattleScene is actively running.
			auto dec = g_sp.client.evaluate_live_edge();
			if (g_sp.matchSimStarted && !needDisengage && !needLaunch)
			{
				if (g_sp.hasActiveStep &&
				    g_sp.activeFrameIndex >= 0 &&
				    g_sp.activeFrameIndex != g_sp.lastVerifiedCrcFrame &&
				    g_sp.client.has_expected_crc(g_sp.activeFrameIndex))
				{
					const int32_t doneFrame = g_sp.activeFrameIndex;
					const uint32_t localCrc = Smash4Online::ComputeGameplayChecksum(doneFrame);
					(void)VerifyCompletedFrameCrcLocked(localCrc);
				}
				StepPlaybackFrameLocked(lk, /*allowBufferWait=*/true, needDisengage, dec);
			}
			else
			{
				// Keep host audio muted while waiting for S4SH header, between games, or loading BattleScene
				// (in RoomWatch before leaving Room CSS, keep Room CSS/chat audio unmuted!).
				ApplyHostAudioMuteLocked(true, /*isBuffering=*/false, /*fastForwardCatchup=*/false, /*gameFinished=*/false);
			}

			UpdateOverlaySnapshotLocked(dec);

			if (isRw)
			{
				// RoomWatch NEVER closes Cemu; instead arms clean return to Room CSS!
				EvaluateAndArmRoomWatchExitLocked();
				if (g_sp.rwExitPending)
					needLaunch = false;
			}
			else
			{
				// Clean exit on stream end once 5-second countdown expires (when closeOnEnd == true and not autoPlay), or user clicked Exit.
				const bool hasNextQueued = (g_sp.activeQueueIndex + 1u) < g_sp.comm.queue.size();
				const bool streamFinished =
					g_sp.overlay.phase == UiPillPhase::kEnded &&
					g_sp.comm.streamOver &&
					!hasNextQueued;
				const bool countdownDoneForClose =
					streamFinished && g_sp.comm.closeOnEnd && !g_sp.comm.autoPlay && g_sp.endCountdown.expired;
				if ((g_sp.exitRequested || countdownDoneForClose) &&
				    !g_sp.closeTriggered &&
				    !g_shutdownRequestedAtomic.load(std::memory_order_acquire))
				{
					g_sp.closeTriggered = true;
					g_sp.statusDirty = true;
					needCloseApp = true;
				}
				WriteStatusJsonLocked(needCloseApp);
			}
		}

		if (needDisengage)
		{
			// Keep host audio muted across between-game BaseSnapshot resets (only unmute on close/shutdown).
			g_hostAudioMute.SetMuted(!needCloseApp);
			// DisengageGameplayMatchRollback clears spectate playback atomically with
			// g_sessionRunning inside ScopedParallelCore2Pause.
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
		}
		if (needLaunch)
		{
			{
				std::lock_guard slk(Smash4Online::Detail::g_mtx);
				Smash4Online::Detail::g_replayRuleOverrides = launchRuleOverrides;
			}
			Smash4Online::Detail::g_gcSlotMask.store(launchGcMask, std::memory_order_release);
			Smash4Online::PublishRollbackSlotPadTypesFromSetup(launchSetup);
			Rollback::SpectatePlaybackSource spSource{};
			spSource.tryGetGcInput = [](int32_t port, GameCube::PadStatus& out) noexcept -> bool {
				return (port >= 0 && port < 8) && TryGetActiveGcInput(static_cast<uint32_t>(port), out);
			};
			spSource.tryGetPadInput = [](int32_t slot, Rollback::PadInput& out) noexcept -> bool {
				if (!IsActiveMatchPlayback() || slot < 0 || slot >= 8)
					return false;
				std::lock_guard lk(g_sp.mtx);
				const uint8_t bit = static_cast<uint8_t>(1u << slot);
				if (!g_sp.hasActiveStep || (g_sp.activePortsMask & bit) == 0u || (g_sp.activeGcMask & bit) != 0u)
					return false;
				const auto& p = g_sp.activeRawPads[static_cast<size_t>(slot)];
				out = {};
				const auto slotPt = g_sp.activeSlotPadTypes[static_cast<size_t>(slot)];
				if (smash4_online::is_native_kpad_pad_type(slotPt))
				{
					smash4_online::Smash4Kpad kpad = smash4_online::replay_pad_to_smash4_kpad(p);
					smash4_online::canonicalize_smash4_kpad(kpad, slotPt);
					out.hasRawKpad = true;
					out.kpadDevType = smash4_online::kpad_dev_type_for_pad_type(slotPt);
					out.kpadHold = kpad.wpad_hold;
					out.kpadFsStickX = smash4_online::dequantize_kpad_fs_stick(kpad.fs_sx);
					out.kpadFsStickY = smash4_online::dequantize_kpad_fs_stick(kpad.fs_sy);
					out.kpadAccSpeed = smash4_online::dequantize_kpad_acc_speed(kpad.acc_speed_q8);
					out.kpadAccX = smash4_online::dequantize_kpad_acc_axis(kpad.acc_x_q7);
					out.kpadAccY = smash4_online::dequantize_kpad_acc_axis(kpad.acc_y_q7);
					out.kpadAccVertX = smash4_online::dequantize_kpad_acc_vert_x(kpad.acc_vert_x_q7);
					out.lx = out.kpadFsStickX;
					out.ly = out.kpadFsStickY;
					return true;
				}
				out.buttons = g_sp.activeVpadHold[static_cast<size_t>(slot)];
				out.lx = std::clamp(static_cast<float>(p.sx) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
				out.ly = std::clamp(static_cast<float>(p.sy) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
				out.rx = std::clamp(static_cast<float>(p.cx) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
				out.ry = std::clamp(static_cast<float>(p.cy) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
				out.triggerL = std::clamp(static_cast<float>(p.tl) / static_cast<float>(wiiunet::smash4::kTriggerMax), 0.0f, 1.0f);
				out.triggerR = std::clamp(static_cast<float>(p.tr) / static_cast<float>(wiiunet::smash4::kTriggerMax), 0.0f, 1.0f);
				return true;
			};
			Rollback::SetSpectatePlayback(true, launchPortsMask, launchGcMask, spSource);
			cemuLog_log(LogType::Force,
				"[Smash4Spectate] Launching live spectate match (stage={} form={} style={} dmgRatio={} items={} hcPct={} seed=0x{:016x} ports=0x{:x} gcMask=0x{:x})",
				launchSetup.stageId, launchSetup.stageForm,
				static_cast<unsigned>(launchRuleOverrides.style),
				static_cast<unsigned>(launchRuleOverrides.damageRatio),
				static_cast<unsigned>(launchRuleOverrides.itemFrequency),
				static_cast<unsigned>(launchRuleOverrides.handicapPct),
				launchSetup.matchSeed, launchPortsMask, launchGcMask);
			if (!Smash4Online::RequestMatchLaunch(launchSetup))
			{
				Rollback::SetSpectatePlayback(false, 0u, 0u, {});
				std::lock_guard slk(Smash4Online::Detail::g_mtx);
				Smash4Online::Detail::g_replayRuleOverrides = {};
			}
		}
		if (needCloseApp && !g_shutdownRequestedAtomic.load(std::memory_order_acquire))
		{
			g_hostAudioMute.SetMuted(false);
			cemuLog_log(LogType::Force, "[Smash4Spectate] Stream ended (closeOnEnd/Exit) -> requesting clean Cemu close");
			(void)ForGloryOnline::CoreBackend::RequestCleanClose();
		}
#endif
	}

	bool TryGetActiveGcInput(uint32_t globalPort, GameCube::PadStatus& outPad) noexcept
	{
		if (!IsActiveMatchPlayback() || globalPort >= 8u)
			return false;
		std::lock_guard lk(g_sp.mtx);
		const uint8_t bit = static_cast<uint8_t>(1u << globalPort);
		if (!g_sp.hasActiveStep || (g_sp.activePortsMask & bit) == 0u || (g_sp.activeGcMask & bit) == 0u)
			return false;
		outPad = g_sp.activeGcPads[globalPort];
		return true;
	}

	bool TryGetActiveVpadInput(int channel,
	                           uint32_t& hold, uint32_t& trig, uint32_t& release,
	                           float& lx, float& ly, float& rx, float& ry) noexcept
	{
		if (!IsActiveMatchPlayback() || channel != 0)
			return false;
		std::lock_guard lk(g_sp.mtx);
		if (!g_sp.hasActiveStep || (g_sp.activePortsMask & 1u) == 0u || (g_sp.activeGcMask & 1u) != 0u)
			return false;
		const auto& p = g_sp.activeRawPads[0];
		hold = g_sp.activeVpadHold[0];
		trig = g_sp.activeVpadTrig[0];
		release = g_sp.activeVpadRelease[0];
		lx = std::clamp(static_cast<float>(p.sx) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
		ly = std::clamp(static_cast<float>(p.sy) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
		rx = std::clamp(static_cast<float>(p.cx) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
		ry = std::clamp(static_cast<float>(p.cy) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
		return true;
	}

	bool TryGetActiveKpadCanonicalInput(int channel,
	                                    uint32_t& hold, uint32_t& trig, uint32_t& release,
	                                    float& lx, float& ly, float& rx, float& ry) noexcept
	{
		if (!IsActiveMatchPlayback() || channel < 0 || channel > 6)
			return false;
		const uint32_t slot = static_cast<uint32_t>(channel + 1);
		std::lock_guard lk(g_sp.mtx);
		const uint8_t bit = static_cast<uint8_t>(1u << slot);
		if (!g_sp.hasActiveStep || (g_sp.activePortsMask & bit) == 0u || (g_sp.activeGcMask & bit) != 0u)
			return false;
		const auto& p = g_sp.activeRawPads[slot];
		hold = g_sp.activeVpadHold[slot];
		trig = g_sp.activeVpadTrig[slot];
		release = g_sp.activeVpadRelease[slot];
		lx = std::clamp(static_cast<float>(p.sx) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
		ly = std::clamp(static_cast<float>(p.sy) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
		rx = std::clamp(static_cast<float>(p.cx) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
		ry = std::clamp(static_cast<float>(p.cy) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
		return true;
	}

	OverlaySnapshot GetOverlaySnapshot()
	{
		std::lock_guard lk(g_sp.mtx);
		auto snap = g_sp.overlay;
		snap.multiview = g_sp.multiviewEnabled;
		snap.multiviewZoomed = g_sp.overlay.multiviewZoomed || g_multiviewZoomedAtomic.load(std::memory_order_acquire);
		return snap;
	}

	ChatSnapshot GetChatSnapshot()
	{
		std::lock_guard lk(g_sp.mtx);
		return g_sp.chat;
	}

	void RequestCatchUpToLive() noexcept
	{
		{
			std::lock_guard lk(g_sp.mtx);
			if (!g_sp.enabled)
				return;
			g_sp.userDroppedCatchUp = false;
			const auto st = g_sp.client.status();
			if (st.buffered_ahead_frames > smash4_online::kSpectateDefaultLiveBufferFrames)
			{
				g_sp.forceCatchUp = true;
				g_sp.overlay.catchingUp = true;
				g_sp.overlay.userDroppedCatchUp = false;
				g_sp.overlay.phase = UiPillPhase::kBehindLive;
			}
			else
			{
				g_sp.forceCatchUp = false;
				g_sp.overlay.catchingUp = false;
				g_sp.overlay.userDroppedCatchUp = false;
				if (g_sp.overlay.phase == UiPillPhase::kBehindLive)
					g_sp.overlay.phase = UiPillPhase::kLive;
			}
			g_sp.statusDirty = true;
			WriteStatusJsonLocked(true);
		}
		g_sp.bufferWaitCv.notify_all();
	}

	void CancelCatchUpAndWatchHere() noexcept
	{
		std::lock_guard lk(g_sp.mtx);
		if (!g_sp.enabled)
			return;
		g_sp.forceCatchUp = false;
		g_sp.catchupProgress = {};
		g_sp.overlay.catchingUp = false;
		g_sp.overlay.muteAudio = false;
		g_sp.overlay.presentStride = 1u;
		const auto st = g_sp.client.status();
		if (st.buffered_ahead_frames <= kDroppedBehindExitFrames)
		{
			g_sp.userDroppedCatchUp = false;
			g_sp.overlay.userDroppedCatchUp = false;
			if (g_sp.overlay.phase == UiPillPhase::kBehindLive)
				g_sp.overlay.phase = UiPillPhase::kLive;
		}
		else
		{
			g_sp.userDroppedCatchUp = true;
			g_sp.overlay.userDroppedCatchUp = true;
			if (g_sp.overlay.phase == UiPillPhase::kLive)
				g_sp.overlay.phase = UiPillPhase::kBehindLive;
		}
		if (g_sp.matchSimStarted)
			g_hostAudioMute.SetMuted(false);
		g_muteAudioCatchupAtomic.store(false, std::memory_order_release);
		g_skipPresentCatchupAtomic.store(false, std::memory_order_release);
#if !defined(CEMU_SPECTATE_HEADLESS_TEST)
		Rollback::SetSpectatePlaybackPacing(1.0f, false, false, true);
#endif
		g_sp.statusDirty = true;
		WriteStatusJsonLocked(true);
	}

	void CancelEndCountdown() noexcept
	{
		{
			std::lock_guard lk(g_sp.mtx);
			if (!g_sp.enabled)
				return;
			CancelEndCountdownState(g_sp.endCountdown);
			g_sp.overlay.endCountdownActive = false;
			g_sp.overlay.endCountdownSecondsLeft = 0u;
			g_sp.statusDirty = true;
			WriteStatusJsonLocked(true);
		}
		g_sp.bufferWaitCv.notify_all();
	}

	void RequestExitSpectate()
	{
		bool triggerNow = false;
		{
			std::lock_guard lk(g_sp.mtx);
			if (!g_sp.enabled)
				return;
			g_sp.exitRequested = true;
			g_sp.statusDirty = true;
			if (IsRoomWatchLocked())
			{
				g_sp.rwExitPending = true;
				g_sp.rwExitNotice.clear();
				g_roomWatchExitPendingAtomic.store(true, std::memory_order_release);
			}
			else
			{
				WriteStatusJsonLocked(true);
				if (!g_sp.closeTriggered)
				{
					g_sp.closeTriggered = true;
					triggerNow = true;
				}
			}
		}
		g_sp.bufferWaitCv.notify_all();
		if (triggerNow)
			(void)ForGloryOnline::CoreBackend::RequestCleanClose();
	}

	bool QueueChatSend(const std::string& text)
	{
		std::lock_guard lk(g_sp.mtx);
		if (!g_sp.enabled || !g_sp.chat.active || g_sp.chat.over || g_sp.chat.streamId.empty() || text.empty())
			return false;
		if (g_sp.chatOutbox.size() >= kMaxChatOutboxEntries)
			g_sp.chatOutbox.erase(g_sp.chatOutbox.begin());
		ChatOutboxEntry e{};
		e.seq = g_sp.nextOutboxSeq++;
		e.stream = g_sp.chat.streamId;
		e.kind = ChatOutboxEntry::Kind::kSend;
		e.text = text.substr(0u, 200u);
		g_sp.chatOutbox.push_back(std::move(e));
		g_sp.statusDirty = true;
		WriteStatusJsonLocked(true);
		return true;
	}

	void QueueChatSetHidden(const std::string& uid, bool hidden)
	{
		std::lock_guard lk(g_sp.mtx);
		if (!g_sp.enabled || !g_sp.chat.active || g_sp.chat.streamId.empty() || uid.empty())
			return;
		if (hidden)
		{
			if (std::find(g_sp.chat.hiddenUids.begin(), g_sp.chat.hiddenUids.end(), uid) == g_sp.chat.hiddenUids.end())
				g_sp.chat.hiddenUids.push_back(uid);
		}
		else
		{
			g_sp.chat.hiddenUids.erase(
				std::remove(g_sp.chat.hiddenUids.begin(), g_sp.chat.hiddenUids.end(), uid),
				g_sp.chat.hiddenUids.end());
		}
		if (g_sp.chatOutbox.size() >= kMaxChatOutboxEntries)
			g_sp.chatOutbox.erase(g_sp.chatOutbox.begin());
		ChatOutboxEntry e{};
		e.seq = g_sp.nextOutboxSeq++;
		e.stream = g_sp.chat.streamId;
		e.kind = ChatOutboxEntry::Kind::kHide;
		e.targetUid = uid;
		e.hidden = hidden;
		g_sp.chatOutbox.push_back(std::move(e));
		g_sp.statusDirty = true;
		WriteStatusJsonLocked(true);
	}

	bool IsChatUserHidden(const std::string& uid)
	{
		std::lock_guard lk(g_sp.mtx);
		return std::find(g_sp.chat.hiddenUids.begin(), g_sp.chat.hiddenUids.end(), uid) != g_sp.chat.hiddenUids.end();
	}

	bool QueueChatReportLine(uint64_t lineId)
	{
		std::lock_guard lk(g_sp.mtx);
		if (!g_sp.enabled || !g_sp.chat.active || g_sp.chat.streamId.empty() || lineId == 0u)
			return false;
		if (g_sp.chatOutbox.size() >= kMaxChatOutboxEntries)
			g_sp.chatOutbox.erase(g_sp.chatOutbox.begin());
		ChatOutboxEntry e{};
		e.seq = g_sp.nextOutboxSeq++;
		e.stream = g_sp.chat.streamId;
		e.kind = ChatOutboxEntry::Kind::kReport;
		e.reportLineId = lineId;
		g_sp.chatOutbox.push_back(std::move(e));
		g_sp.statusDirty = true;
		WriteStatusJsonLocked(true);
		return true;
	}

	bool QueueChatReportUser(const std::string& uid)
	{
		uint64_t latestLineId = 0u;
		{
			std::lock_guard lk(g_sp.mtx);
			for (auto it = g_sp.chat.lines.rbegin(); it != g_sp.chat.lines.rend(); ++it)
			{
				if (it->uid == uid && it->id != 0u)
				{
					latestLineId = it->id;
					break;
				}
			}
		}
		return (latestLineId != 0u) ? QueueChatReportLine(latestLineId) : false;
	}

	void QueueSpectatorsListRequest(bool nextPage)
	{
		std::lock_guard lk(g_sp.mtx);
		if (!g_sp.enabled || !g_sp.chat.active || g_sp.chat.streamId.empty())
			return;
		if (g_sp.chatOutbox.size() >= kMaxChatOutboxEntries)
			g_sp.chatOutbox.erase(g_sp.chatOutbox.begin());
		ChatOutboxEntry e{};
		e.seq = g_sp.nextOutboxSeq++;
		e.stream = g_sp.chat.streamId;
		e.kind = ChatOutboxEntry::Kind::kList;
		e.listNext = nextPage;
		g_sp.chatOutbox.push_back(std::move(e));
		g_sp.statusDirty = true;
		WriteStatusJsonLocked(true);
	}

	PacingStateForTest GetLastPacingStateForTest() noexcept
	{
		std::lock_guard lk(g_sp.mtx);
		return g_sp.lastPacing;
	}

	void SetTestClockMsForTest(std::optional<uint64_t> nowMs) noexcept
	{
		if (nowMs.has_value())
		{
			g_testClockMsAtomic.store(*nowMs, std::memory_order_release);
			g_useTestClockAtomic.store(true, std::memory_order_release);
		}
		else
		{
			g_useTestClockAtomic.store(false, std::memory_order_release);
		}
	}

	void SetLocalUnownedDlcStageMaskForTest(std::optional<uint8_t> unownedMask) noexcept
	{
		g_testUnownedDlcStageMaskAtomic.store(
			unownedMask.has_value() ? static_cast<int>(*unownedMask) : -1,
			std::memory_order_release);
	}

	bool IsHostAudioMutedForTest() noexcept
	{
		return g_hostAudioMute.IsMuted();
	}

	bool PollOnceForTest(bool launchReady, bool inMatch, bool* outRequestedLaunch, Smash4Online::MatchSetup* outSetup, bool allowBufferWait)
	{
		if (outRequestedLaunch)
			*outRequestedLaunch = false;
		std::unique_lock lk(g_sp.mtx);
		if (!g_sp.enabled)
			return false;
		const bool isRw = IsRoomWatchLocked();
		g_sp.baseSnapshotReady = launchReady;
		bool dummyD = false;
		if (!isRw)
			(void)PollCommJsonLocked(true, dummyD);
		TailOrDrainActiveStreamLocked();
		if (!isRw)
			PollChatFilesLocked(true);
		const size_t maxAdvances = ActiveQueueCountLocked();
		for (size_t adv = 0u; adv < maxAdvances; ++adv)
		{
			if (!AdvanceToNextQueuedGameIfReadyLocked(dummyD))
				break;
			TailOrDrainActiveStreamLocked();
		}

		if (launchReady &&
		    !g_sp.matchLaunchedForCurrentFile &&
		    !g_sp.dlcStageStandby &&
		    !g_sp.dlcStageColdBlocked &&
		    !g_sp.rwExitPending &&
		    !g_sp.rwFatalError &&
		    g_sp.client.is_header_armed())
		{
			const uint16_t incomingStageId = g_sp.client.match_setup().stage_id;
			const uint8_t unownedMask = ResolveLocalSpectateUnownedDlcStageMask();
			if (Smash4Online::ShouldBlockPlaybackForUnownedDlcStage(incomingStageId, unownedMask))
			{
				g_sp.dlcStandbyStageId = incomingStageId;
				g_sp.statusDirty = true;
				if (isRw)
				{
					g_sp.dlcStageStandby = true;
					ApplyHostAudioMuteLocked(true, /*isBuffering=*/false, /*fastForwardCatchup=*/false, /*gameFinished=*/false);
				}
				else if (!g_sp.hasLaunchedAnyBaseGame)
				{
					g_hostAudioMute.SetMuted(true);
					g_sp.dlcStageColdBlocked = true;
					g_sp.dlcColdBlockError =
						"This match is currently on a DLC stage. Add your Smash 4 USA DLC folder in Settings to spectate DLC stages.";
				}
				else
				{
					g_hostAudioMute.SetMuted(true);
					g_sp.dlcStageStandby = true;
				}
			}
			else
			{
				Smash4Online::MatchSetup s{};
				Smash4Online::ReplayRuleOverrides testOv{};
				uint8_t gcMask = 0u;
				if (BuildMatchSetupFromSpectateHeader(g_sp.client.stream_header(), g_sp.client.match_setup(), s, gcMask, &testOv))
				{
					g_sp.matchLaunchedForCurrentFile = true;
					g_sp.hasLaunchedAnyBaseGame = true;
					if (isRw)
						g_sp.rwHasLeftCss = true;
					g_sp.matchSimStarted = inMatch;
					g_sp.dlcStageStandby = false;
					g_sp.dlcStageColdBlocked = false;
					g_sp.lastVerifiedCrcFrame = -1;
					g_sp.desyncLoggedForCurrentGame = false;
					g_sp.activeStageId = s.stageId;
					g_sp.activeStageForm = s.stageForm;
					g_sp.activeHandicapPct = testOv.handicapPct;
					for (size_t si = 0u; si < 8u; ++si)
						g_sp.activeHandicapIdxs[si] = s.players[si].handicapIdx;
					g_sp.activePortsMask = g_sp.client.match_setup().active_player_mask;
					g_sp.activeGcMask = gcMask;
					ArmDenseSlotMapLocked(g_sp.client.match_setup());
					g_sp.statusDirty = true;
					if (outRequestedLaunch)
						*outRequestedLaunch = true;
					if (outSetup)
						*outSetup = std::move(s);
				}
			}
		}

		smash4_online::SpectateLiveEdgeDecision dec{};
		if (inMatch && g_sp.matchLaunchedForCurrentFile)
		{
			g_sp.matchSimStarted = true;
			StepPlaybackFrameLocked(lk, allowBufferWait, dummyD, dec);
		}
		else
		{
			ApplyHostAudioMuteLocked(true, /*isBuffering=*/false, /*fastForwardCatchup=*/false, /*gameFinished=*/false);
			dec = g_sp.client.evaluate_live_edge();
		}
		UpdateOverlaySnapshotLocked(dec);
		if (isRw)
			EvaluateAndArmRoomWatchExitLocked();
		else
			WriteStatusJsonLocked(true);
		return true;
	}

	bool VerifyCompletedFrameCrcForTest(uint32_t localGameplayCrc, bool* outMatched, bool* outLoggedDesync)
	{
		std::lock_guard lk(g_sp.mtx);
		return VerifyCompletedFrameCrcLocked(localGameplayCrc, outMatched, outLoggedDesync);
	}

	smash4_online::SpectateClientStatus GetClientStatusForTest()
	{
		std::lock_guard lk(g_sp.mtx);
		return g_sp.client.status();
	}

	bool WaitWhileBufferingForTest(uint32_t maxWaitMs)
	{
		std::unique_lock lk(g_sp.mtx);
		if (const auto repaintCb = g_bufferingRepaintCb.load(std::memory_order_acquire))
			repaintCb();
		return g_sp.bufferWaitCv.wait_for(lk, std::chrono::milliseconds(maxWaitMs), []() {
			return !g_sp.enabled || g_sp.exitRequested || g_sp.closeTriggered ||
			       g_shutdownRequestedAtomic.load(std::memory_order_acquire);
		});
	}

	bool RunEndCountdownHoldStepForTest(uint32_t maxWaitMs, bool* outNeedDisengage)
	{
		bool needDisengage = false;
		const auto tStart = std::chrono::steady_clock::now();
		std::unique_lock lk(g_sp.mtx);
		if (!g_sp.enabled)
			return false;
		smash4_online::SpectateLiveEdgeDecision dec = g_sp.client.evaluate_live_edge();
		auto shouldFreezeNow = [&]() -> bool {
			const auto stNow = g_sp.client.status();
			const bool curCutNow = IsCurrentQueueEntryCutLocked();
			const bool hasNext = (g_sp.activeQueueIndex + 1u) < g_sp.comm.queue.size();
			const bool finishedNow = IsCurrentSpectateGameFinished(
				g_sp.matchLaunchedForCurrentFile,
				stNow.phase,
				curCutNow,
				stNow.buffered_ahead_frames,
				g_sp.baseSnapshotReady,
				stNow.header_armed,
				g_sp.comm.streamOver,
				hasNext);
			return ShouldFreezeGuestSimAtGameEnd(
				finishedNow,
				hasNext,
				g_sp.exitRequested,
				g_sp.closeTriggered,
				g_shutdownRequestedAtomic.load(std::memory_order_acquire),
				g_sp.comm.streamOver,
				g_sp.comm.closeOnEnd,
				g_sp.comm.autoPlay,
				g_sp.endCountdown.expired);
		};
		bool frozeAtLeastOnce = false;
		while (g_sp.enabled && !needDisengage && shouldFreezeNow())
		{
			frozeAtLeastOnce = true;
			g_hostAudioMute.SetMuted(true);
			UpdateOverlaySnapshotLocked(dec);
			WriteStatusJsonLocked(g_sp.statusDirty);
			if (!shouldFreezeNow())
				break;
			const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - tStart).count();
			if (elapsedMs >= static_cast<long long>(maxWaitMs))
				break;
			if (const auto repaintCb = g_bufferingRepaintCb.load(std::memory_order_acquire))
				repaintCb();
			const bool cancelledBefore = g_sp.endCountdown.cancelled;
			g_sp.bufferWaitCv.wait_for(lk, std::chrono::milliseconds(16), [&]() {
				return !g_sp.enabled || g_sp.exitRequested || g_sp.closeTriggered ||
				       g_shutdownRequestedAtomic.load(std::memory_order_acquire) ||
				       g_sp.endCountdown.cancelled != cancelledBefore;
			});
			bool dummyD = false;
			(void)PollCommJsonLocked(true, dummyD);
			if (dummyD)
			{
				needDisengage = true;
				break;
			}
			TailActiveSm4LiveLocked();
			bool nextD = false;
			if (AdvanceToNextQueuedGameIfReadyLocked(nextD))
			{
				if (nextD)
					needDisengage = true;
				break;
			}
			dec = g_sp.client.evaluate_live_edge();
		}
		if (outNeedDisengage)
			*outNeedDisengage = needDisengage;
		return frozeAtLeastOnce;
	}
} // namespace Smash4Spectate
