#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"
#include "smash4_online/input_display.h"
#include "smash4_online/plugins/sound_settings_plugin.h"

#include <picojson.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#endif

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		uint64_t g_ipcPollCounter = 0u;
		uint64_t g_lastIpcPollMs = 0u;
		uint64_t g_lastStatusWriteMs = 0u;
		std::string g_lastStatusPayloadNoTs;
		std::string g_lastIpcReqId;
		std::string g_lastIpcStatus;
		std::string g_lastIpcMsg;
		std::string g_pendingIpcPopupNotice;
		std::atomic<uint8_t> g_localUnownedDlcStageMask{ 0u };
		std::string g_lastDelayIpcReqId;

		void PushPendingIpcPopupNoticeLocked(std::string notice)
		{
			if (!notice.empty())
				g_pendingIpcPopupNotice = std::move(notice);
		}
		std::string g_lastMusicOffIpcReqId;
		std::string g_lastChatAutoCloseIpcReqId;
		std::string g_lastClipHotkeyIpcReqId;
		smash4_online::ClipHotkeyConfig g_clipHotkeyConfig{};
		std::string g_lastInputDisplayIpcReqId;
		bool g_requestUpdateLatched = false;
		std::string g_requestUpdateVersion;
		bool g_seenLauncherIpcThisRun = false;
		std::optional<bool> g_launcherModeTestOverride;
		OfflineDelayPolicyConfig g_offlineDelayPolicy{};

		bool IsLaunchedViaLauncherLocked() noexcept
		{
			if (g_launcherModeTestOverride.has_value())
				return *g_launcherModeTestOverride;
			if (g_seenLauncherIpcThisRun)
				return true;
			const char* lv = LookupEnv4Glory("LAUNCHER_VERSION");
			return (lv && lv[0] != '\0');
		}
		std::optional<int> g_lastOnlineDelayFrames{};
		OfflineDelayChangedFn g_offlineDelayChangedCb = nullptr;
		MuteMusicChangedFn g_muteMusicChangedCb = nullptr;
		ChatAutoCloseChangedFn g_chatAutoCloseChangedCb = nullptr;
		ClipSavedToastFn g_clipSavedToastCb = nullptr;
		InputDisplayChangedFn g_inputDisplayChangedCb = nullptr;

		OfflineDelayRuntimeState CurrentOfflineDelayRuntimeLocked() noexcept
		{
			OfflineDelayRuntimeState st{};
			const auto mmSt = g_mmClient.state();
			st.inOnlineSession = g_transport.IsConnected() || g_hasStoredHandoverPlan || (g_roomScreen == 5u);
			st.searching = (mmSt == smash4_online::MatchmakingState::kQueuing) ||
			               (g_roomScreen == 4u) ||
			               g_directAutoCreatePending;
			st.inOnlineMenuOrRoom = (mmSt == smash4_online::MatchmakingState::kInRoom) ||
			                        g_room.inRoom ||
			                        g_stage.active ||
			                        (g_roomScreen == 2u) ||
			                        (g_roomScreen == 3u);
			st.inOfflineMatch = IsOfflineMatchGameplayScene(g_currentScene) && !st.IsOnlineSuppressed();
			return st;
		}

		void NotifyOfflineDelayPolicyChangedLocked(OfflineDelayChangedFn& cbOut,
		                                           OfflineDelayPolicyConfig& offlineOut,
		                                           DelayPolicyConfig& onlineOut,
		                                           std::optional<int>& lastOnlineOut) noexcept
		{
			cbOut = g_offlineDelayChangedCb;
			offlineOut = g_offlineDelayPolicy;
			onlineOut = g_transport.ActiveDelayPolicy();
			lastOnlineOut = g_lastOnlineDelayFrames;
		}

		std::atomic<uint64_t> g_ipcClaimSeq{ 0u };

		enum class IpcClaimStatus : uint8_t
		{
			NotFound = 0,
			RetryLater,
			Ok,
			Empty,
			TooLarge,
		};

		enum class BackgroundIpcKind : uint8_t
		{
			InputDelay = 0,
			MusicOff,
			ChatAutoClose,
			ClipHotkey,
			InputDisplay,
			JoinRoom,
		};

		struct ClaimedIpcItem
		{
			BackgroundIpcKind kind = BackgroundIpcKind::InputDelay;
			IpcClaimStatus status = IpcClaimStatus::NotFound;
			bool isLegacy = false;
			std::string raw;
		};

		// Shared Windows-safe IPC file claim & read helper used by input-delay.json, music-off.json,
		// clip-hotkey.json, input-display.json, and join-room.json pollers:
		//   1) Never deletes ipcPath when rename fails (transient Windows sharing / AV / os.replace lock).
		//   2) If opening consumedPath fails on transient handle contention (e.g. FILE_SHARE_DELETE),
		//      immediately restores consumedPath -> ipcPath (if no newer file replaced it) and returns
		//      RetryLater so the next worker poll retries without blocking under g_mtx or dropping commands.
		//   3) Removes consumedPath strictly AFTER bytes have been read cleanly.
		// Safe to call WITHOUT holding Detail::g_mtx (uses atomic claim sequence).
		IpcClaimStatus ClaimAndReadIpcFileUnlocked(const std::filesystem::path& ipcPath,
		                                           std::string_view consumedPrefix,
		                                           size_t maxBytes,
		                                           std::string& outRaw)
		{
			outRaw.clear();
			std::error_code ec;
			if (!std::filesystem::is_regular_file(ipcPath, ec) || ec)
				return IpcClaimStatus::NotFound;

			const uint64_t seq = g_ipcClaimSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
			const std::filesystem::path consumedPath =
				ipcPath.parent_path() / (std::string(consumedPrefix) + ".consumed." + std::to_string(seq));
			std::filesystem::rename(ipcPath, consumedPath, ec);
			if (ec)
				return IpcClaimStatus::RetryLater;

			bool readOk = false;
			{
				std::ifstream in(consumedPath, std::ios::in | std::ios::binary);
				if (in.is_open())
				{
					std::ostringstream ss;
					ss << in.rdbuf();
					if (!in.bad())
					{
						outRaw = ss.str();
						readOk = true;
					}
				}
			}

			if (!readOk)
			{
				std::error_code existsEc;
				const bool newerExists = std::filesystem::exists(ipcPath, existsEc) && !existsEc;
				if (!newerExists)
				{
					std::error_code restoreEc;
					std::filesystem::rename(consumedPath, ipcPath, restoreEc);
				}
				else
				{
					std::error_code rmEc;
					std::filesystem::remove(consumedPath, rmEc);
				}
				return IpcClaimStatus::RetryLater;
			}

			std::filesystem::remove(consumedPath, ec);
			if (outRaw.empty())
				return IpcClaimStatus::Empty;
			if (outRaw.size() > maxBytes)
			{
				outRaw.clear();
				return IpcClaimStatus::TooLarge;
			}
			return IpcClaimStatus::Ok;
		}

		// Dedicated background IPC & status disk worker (#611):
		//   - Moves periodic game-status.json heartbeats, mid-match status/active-ranked.json atomic
		//     writes, and active-match inbound IPC file polls completely off the PPC game thread and
		//     strictly outside Detail::g_mtx so host storage stalls (1-5s NTFS / SMR / AV flushes)
		//     can NEVER freeze active 60 FPS rollback matches.
		//   - Coalesces pending writes per target path (latest-wins, O(1) memory) and enforces strict
		//     monotonic generation ordering under m_ioMtx so an older in-flight async write can NEVER
		//     overwrite a newer synchronous menu write or resurrect a removed active-ranked.json.
		//   - Lock hierarchy (strictly acyclic):
		//       Detail::g_mtx -> m_ioMtx (menu sync only) -> m_stateMtx (microseconds, no disk I/O).
		//     Worker thread NEVER acquires Detail::g_mtx.
		class IpcDiskWorker
		{
		public:
			~IpcDiskWorker()
			{
				Stop();
			}

			void SetWriteHookForTest(AtomicWriteHookFn hook)
			{
				std::lock_guard lk(m_hookMtx);
				m_writeHook = std::move(hook);
			}

			void Start(const std::filesystem::path& onlineDir)
			{
				std::lock_guard lifeLk(m_lifecycleMtx);
				StopLocked();
				if (onlineDir.empty())
					return;
				{
					std::lock_guard lk(m_stateMtx);
					m_onlineDir = onlineDir;
					m_stop = false;
					m_running = true;
					m_activeMatch.store(false, std::memory_order_release);
					m_claimedQueue.clear();
					m_pendingWrites.clear();
				}
				m_thread = std::thread([this]() { ThreadMain(); });
			}

			void Stop() noexcept
			{
				std::lock_guard lifeLk(m_lifecycleMtx);
				StopLocked();
			}

			bool IsRunning() const noexcept
			{
				std::lock_guard lk(m_stateMtx);
				return m_running;
			}

			void SetActiveMatch(bool active) noexcept
			{
				const bool prev = m_activeMatch.exchange(active, std::memory_order_acq_rel);
				if (active && !prev)
				{
					std::lock_guard lk(m_stateMtx);
					m_pollImmediate = true;
					m_cv.notify_one();
				}
			}

			void EnqueueAsync(const std::filesystem::path& path, std::string content)
			{
				if (path.empty())
					return;
				bool useAsync = false;
				{
					std::lock_guard lk(m_stateMtx);
					if (m_running && !m_stop)
					{
						useAsync = true;
						const std::string key = NormalizeKey(path);
						const uint64_t seq = ++m_nextSeq;
						m_latestSeq[key] = seq;
						bool replaced = false;
						for (auto& pw : m_pendingWrites)
						{
							if (pw.key == key)
							{
								pw.path = path;
								pw.content = std::move(content);
								pw.seq = seq;
								replaced = true;
								break;
							}
						}
						if (!replaced)
							m_pendingWrites.push_back(PendingWrite{ key, path, std::move(content), seq });
						m_cv.notify_one();
					}
				}
				if (!useAsync)
					WriteSync(path, content);
			}

			bool WriteSync(const std::filesystem::path& path, std::string_view content)
			{
				if (path.empty())
					return false;
				const std::string key = NormalizeKey(path);
				std::lock_guard ioLk(m_ioMtx);
				{
					std::lock_guard lk(m_stateMtx);
					const uint64_t seq = ++m_nextSeq;
					m_latestSeq[key] = seq;
					ErasePendingLocked(key);
				}
				return ExecuteWrite(path, content);
			}

			void RemoveSync(const std::filesystem::path& path) noexcept
			{
				if (path.empty())
					return;
				const std::string key = NormalizeKey(path);
				std::lock_guard ioLk(m_ioMtx);
				{
					std::lock_guard lk(m_stateMtx);
					const uint64_t seq = ++m_nextSeq;
					m_latestSeq[key] = seq;
					ErasePendingLocked(key);
				}
				std::error_code ec;
				std::filesystem::remove(path, ec);
			}

			std::vector<ClaimedIpcItem> DrainClaimedIpc()
			{
				std::lock_guard lk(m_stateMtx);
				std::vector<ClaimedIpcItem> out;
				out.swap(m_claimedQueue);
				return out;
			}

			void FlushForTest() noexcept
			{
				std::unique_lock lk(m_stateMtx);
				m_flushCv.wait(lk, [this]() {
					return !m_running || (m_pendingWrites.empty() && m_inFlightWrites == 0u);
				});
			}

		private:
			struct PendingWrite
			{
				std::string key;
				std::filesystem::path path;
				std::string content;
				uint64_t seq = 0u;
			};

			static std::string NormalizeKey(const std::filesystem::path& p)
			{
				const auto u8 = p.lexically_normal().generic_u8string();
				return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
			}

			void ErasePendingLocked(const std::string& key)
			{
				m_pendingWrites.erase(
					std::remove_if(m_pendingWrites.begin(), m_pendingWrites.end(),
						[&](const PendingWrite& pw) { return pw.key == key; }),
					m_pendingWrites.end());
			}

			bool ExecuteWrite(const std::filesystem::path& path, std::string_view content)
			{
				AtomicWriteHookFn hookCopy;
				{
					std::lock_guard lk(m_hookMtx);
					hookCopy = m_writeHook;
				}
				if (hookCopy)
					return hookCopy(path, content);
				return AtomicWriteFileBytes(path, content);
			}

			void StopLocked() noexcept
			{
				std::thread toJoin;
				{
					std::lock_guard lk(m_stateMtx);
					m_stop = true;
					m_activeMatch.store(false, std::memory_order_release);
					m_cv.notify_all();
					if (m_thread.joinable())
						toJoin = std::move(m_thread);
				}
				if (toJoin.joinable())
					toJoin.join();
				{
					std::lock_guard lk(m_stateMtx);
					m_running = false;
					m_onlineDir.clear();
					m_claimedQueue.clear();
					m_flushCv.notify_all();
				}
			}

			void PollInboundFilesUnlocked(const std::filesystem::path& dir)
			{
				if (dir.empty())
					return;
				auto pushClaimed = [&](BackgroundIpcKind kind, bool isLegacy, IpcClaimStatus st, std::string&& raw) {
					if (st == IpcClaimStatus::NotFound || st == IpcClaimStatus::RetryLater)
						return;
					std::lock_guard lk(m_stateMtx);
					constexpr size_t kMaxQueuedIpc = 64u;
					if (m_claimedQueue.size() < kMaxQueuedIpc)
					{
						m_claimedQueue.push_back(ClaimedIpcItem{ kind, st, isLegacy, std::move(raw) });
					}
				};

				{
					std::string raw;
					const IpcClaimStatus st = ClaimAndReadIpcFileUnlocked(dir / "input-delay.json", "input-delay.json", 8192u, raw);
					pushClaimed(BackgroundIpcKind::InputDelay, false, st, std::move(raw));
				}
				{
					std::string raw;
					const IpcClaimStatus st = ClaimAndReadIpcFileUnlocked(dir / "music-off.json", "music-off.json", 8192u, raw);
					pushClaimed(BackgroundIpcKind::MusicOff, false, st, std::move(raw));
				}
				{
					std::string raw;
					const IpcClaimStatus st = ClaimAndReadIpcFileUnlocked(dir / "chat-autoclose.json", "chat-autoclose.json", 8192u, raw);
					pushClaimed(BackgroundIpcKind::ChatAutoClose, false, st, std::move(raw));
				}
				{
					std::string raw;
					const IpcClaimStatus st = ClaimAndReadIpcFileUnlocked(dir / "clip-hotkey.json", "clip-hotkey.json", 8192u, raw);
					pushClaimed(BackgroundIpcKind::ClipHotkey, false, st, std::move(raw));
				}
				{
					std::string raw;
					const IpcClaimStatus st = ClaimAndReadIpcFileUnlocked(
						dir / "input-display.json",
						"input-display.json",
						smash4_online::input_display::kMaxIpcJsonBytes,
						raw);
					pushClaimed(BackgroundIpcKind::InputDisplay, false, st, std::move(raw));
				}
				{
					std::error_code ec;
					std::filesystem::path ipcPath = dir / "join-room.json";
					bool isLegacy = false;
					bool exists = std::filesystem::is_regular_file(ipcPath, ec) && !ec;
					if (!exists)
					{
						ec.clear();
						ipcPath = dir / "room-request.json";
						isLegacy = true;
						exists = std::filesystem::is_regular_file(ipcPath, ec) && !ec;
					}
					if (exists)
					{
						std::string raw;
						const IpcClaimStatus st = ClaimAndReadIpcFileUnlocked(
							ipcPath,
							isLegacy ? "room-request.json" : "join-room.json",
							32768u,
							raw);
						pushClaimed(BackgroundIpcKind::JoinRoom, isLegacy, st, std::move(raw));
					}
				}
			}

			void ThreadMain()
			{
				uint64_t lastPollMs = 0u;
				while (true)
				{
					PendingWrite job{};
					bool hasJob = false;
					bool doPoll = false;
					std::filesystem::path pollDir;

					{
						std::unique_lock lk(m_stateMtx);
						if (m_pendingWrites.empty() && !m_stop)
						{
							if (m_activeMatch.load(std::memory_order_acquire))
							{
								const bool immediate = m_pollImmediate;
								m_pollImmediate = false;
								if (!immediate)
								{
									m_cv.wait_for(lk, std::chrono::milliseconds(150), [this]() {
										return m_stop || !m_pendingWrites.empty() || m_pollImmediate;
									});
									m_pollImmediate = false;
								}
							}
							else
							{
								m_cv.wait(lk, [this]() {
									return m_stop || !m_pendingWrites.empty() || m_pollImmediate;
								});
								m_pollImmediate = false;
							}
						}

						if (!m_pendingWrites.empty())
						{
							job = std::move(m_pendingWrites.front());
							m_pendingWrites.erase(m_pendingWrites.begin());
							++m_inFlightWrites;
							hasJob = true;
						}
						else if (m_stop)
						{
							break;
						}

						if (!m_stop && m_activeMatch.load(std::memory_order_acquire) && !m_onlineDir.empty())
						{
							const uint64_t nowMs = MonotonicNowMs();
							if (lastPollMs == 0u || (nowMs >= lastPollMs && (nowMs - lastPollMs) >= 150u))
							{
								lastPollMs = nowMs;
								doPoll = true;
								pollDir = m_onlineDir;
							}
						}
					}

					if (hasJob)
					{
						{
							std::lock_guard ioLk(m_ioMtx);
							bool stillCurrent = false;
							{
								std::lock_guard lk(m_stateMtx);
								const auto it = m_latestSeq.find(job.key);
								stillCurrent = (it != m_latestSeq.end() && it->second == job.seq);
							}
							if (stillCurrent)
								(void)ExecuteWrite(job.path, job.content);
						}
						{
							std::lock_guard lk(m_stateMtx);
							if (m_inFlightWrites > 0u)
								--m_inFlightWrites;
							if (m_pendingWrites.empty() && m_inFlightWrites == 0u)
								m_flushCv.notify_all();
						}
					}

					if (doPoll)
						PollInboundFilesUnlocked(pollDir);
				}

				std::lock_guard lk(m_stateMtx);
				m_running = false;
				m_flushCv.notify_all();
			}

			std::mutex m_lifecycleMtx;
			mutable std::mutex m_stateMtx;
			std::mutex m_ioMtx;
			std::mutex m_hookMtx;
			std::condition_variable m_cv;
			std::condition_variable m_flushCv;
			std::thread m_thread;
			std::filesystem::path m_onlineDir;
			bool m_stop = false;
			bool m_running = false;
			bool m_pollImmediate = false;
			std::atomic<bool> m_activeMatch{ false };
			uint64_t m_nextSeq = 0u;
			uint32_t m_inFlightWrites = 0u;
			std::unordered_map<std::string, uint64_t> m_latestSeq;
			std::vector<PendingWrite> m_pendingWrites;
			std::vector<ClaimedIpcItem> m_claimedQueue;
			AtomicWriteHookFn m_writeHook;
		};

		IpcDiskWorker g_ipcDiskWorker;

		bool IsActiveMatchForNonBlockingIpcLocked() noexcept
		{
			return g_transport.IsConnected() ||
			       (g_roomScreen == 5u) ||
			       (g_currentScene == "MeleeScene");
		}

		void StartIpcDiskWorker(const std::filesystem::path& onlineDir)
		{
			g_ipcDiskWorker.Start(onlineDir);
		}

		void StopIpcDiskWorker() noexcept
		{
			g_ipcDiskWorker.Stop();
		}

		void SetIpcDiskWorkerActiveMatch(bool activeMatch) noexcept
		{
			g_ipcDiskWorker.SetActiveMatch(activeMatch);
		}

		bool IsIpcDiskWorkerRunning() noexcept
		{
			return g_ipcDiskWorker.IsRunning();
		}

		void FlushIpcDiskWorkerForTest() noexcept
		{
			g_ipcDiskWorker.FlushForTest();
		}

		void SetAtomicWriteHookForTest(AtomicWriteHookFn hook)
		{
			g_ipcDiskWorker.SetWriteHookForTest(std::move(hook));
		}

		void UnlinkActiveRankedSidecarLocked()
		{
			if (g_onlineDir.empty())
				return;
			g_ipcDiskWorker.RemoveSync(g_onlineDir / "active-ranked.json");
		}

		void WriteActiveRankedSidecarLocked()
		{
			if (g_onlineDir.empty())
				return;
			if (!HasActiveUnfinishedRankedSetLocked())
			{
				UnlinkActiveRankedSidecarLocked();
				return;
			}
			const int pid =
#if defined(_WIN32)
				::_getpid();
#else
				static_cast<int>(::getpid());
#endif
			const uint64_t nowMs = UnixNowMs();
			if (g_rankedStartedAtMs == 0u)
				g_rankedStartedAtMs = nowMs;

			picojson::object root;
			root["version"] = picojson::value(1.0);
			root["pid"] = picojson::value(static_cast<double>(pid));
			root["matchId"] = picojson::value(g_rankedMatchId);
			root["uid"] = picojson::value(g_userIdentity.uid_str);
			root["beforeStageSelect"] = picojson::value(!g_rankedEnteredStageSelect);
			root["game1Live"] = picojson::value(g_rankedGame1Live);
			root["gamesCompleted"] = picojson::value(static_cast<double>(g_rankedGamesCompleted));
			root["startedAtMs"] = picojson::value(static_cast<double>(g_rankedStartedAtMs));
			root["updatedAtMs"] = picojson::value(static_cast<double>(nowMs));

			const std::filesystem::path finalPath = g_onlineDir / "active-ranked.json";
			std::string serialized = picojson::value(root).serialize();
			if (IsActiveMatchForNonBlockingIpcLocked() && g_ipcDiskWorker.IsRunning())
				g_ipcDiskWorker.EnqueueAsync(finalPath, std::move(serialized));
			else
				(void)g_ipcDiskWorker.WriteSync(finalPath, serialized);
		}

		void WriteGameStatusLocked(bool force, bool forceSync)
		{
			if (g_onlineDir.empty())
				return;
			bool hasFocus = false;
			bool isFocused = false;
			if (g_windowFocusIpc.provider)
			{
				isFocused = g_windowFocusIpc.provider();
				hasFocus = true;
			}
			else if (g_windowFocusIpc.hasReported.load(std::memory_order_acquire))
			{
				isFocused = g_windowFocusIpc.reportedFocused.load(std::memory_order_acquire);
				hasFocus = true;
			}
			const bool focusPending = g_windowFocusIpc.flushPending.load(std::memory_order_acquire);
			const bool focusChanged = hasFocus && (!g_windowFocusIpc.hasWritten || isFocused != g_windowFocusIpc.writtenFocused);
			const uint64_t now = MonotonicNowMs();
			if (!force && !focusPending && !focusChanged && (now - g_lastStatusWriteMs) < 250u)
				return;

			const auto mmSt = g_mmClient.state();
			const bool inMatch = g_transport.IsConnected() || (g_roomScreen == 5u) || (g_currentScene == "MeleeScene");
			const bool isDirectActive =
				(g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
			const bool searching = (mmSt == smash4_online::MatchmakingState::kQueuing) ||
			                       (g_roomScreen == 4u) ||
			                       g_directAutoCreatePending ||
			                       (mmSt == smash4_online::MatchmakingState::kInRoom && isDirectActive);
			const bool inRoom = (mmSt == smash4_online::MatchmakingState::kInRoom || g_room.inRoom || g_roomScreen == 3u) &&
			                    !isDirectActive;
			const bool onCss = (g_roomScreen == 2u || g_roomScreen == 3u ||
			                    g_currentScene == "CharacterSelectNormalScene" ||
			                    g_currentScene == "MeleeLocalSequenceScene");

			const bool playInSwitching =
				(mmSt == smash4_online::MatchmakingState::kPlayInSwitching) ||
				(g_activePlayInSwitch.has_value() && g_activePlayInSwitch->pending);
			const bool inUnfinishedRankedSet = HasActiveUnfinishedRankedSetLocked();
			const char* stateStr = (inMatch || searching || playInSwitching || inUnfinishedRankedSet) ? "busy" : "idle";
			const char* screenStr = "menus";
			if (playInSwitching)
				screenStr = "switching";
			else if (inMatch)
				screenStr = "match";
			else if (searching)
				screenStr = "searching";
			else if (inRoom)
				screenStr = "room";
			else if (onCss)
				screenStr = "online-css";

			std::string roomCode;
			if (inRoom)
			{
				roomCode = g_mmClient.room_code();
				if (roomCode.empty() && g_room.inRoom)
					roomCode = g_room.code;
			}

			const int pid =
#if defined(_WIN32)
				::_getpid();
#else
				static_cast<int>(::getpid());
#endif
			const std::string activeModKey = ActiveModRulesetKeyLocked();

			picojson::object root;
			root["version"] = picojson::value(1.0);
			root["engine"] = picojson::value(std::string("cemu-poyo"));
			root["modKey"] = picojson::value(activeModKey.empty() ? std::string("smash4") : activeModKey);
			root["activeManifestSha256"] = picojson::value(
				BytesToHexLower(g_activeManifestSha256.data(), g_activeManifestSha256.size()));
			root["state"] = picojson::value(std::string(stateStr));
			root["screen"] = picojson::value(std::string(screenStr));
			if (inRoom && !roomCode.empty())
			{
				uint8_t openSlots = 0u;
				uint8_t occupiedSlots = 0u;
				for (const auto& sl : g_room.slots)
				{
					if (sl.open)
						++openSlots;
					if (sl.occupied)
						++occupiedSlots;
				}
				uint8_t maxPlayers = openSlots;
				if (maxPlayers == 0u && mmSt == smash4_online::MatchmakingState::kInRoom)
					maxPlayers = g_mmClient.room_max_players();
				if (maxPlayers == 0u)
					maxPlayers = 4u;
				maxPlayers = std::clamp<uint8_t>(maxPlayers, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));

				const bool hasAuthoritativeRoster =
					g_hasRoomRosterSnapshot &&
					!g_lastRoomRosterCode.empty() &&
					(ToUpperAscii(g_lastRoomRosterCode) == ToUpperAscii(roomCode));
				const uint8_t curPlayers = ResolveRoomStatusPlayerCount(
					hasAuthoritativeRoster,
					occupiedSlots,
					mmSt == smash4_online::MatchmakingState::kInRoom,
					g_mmClient.room_current_players(),
					g_roomReplyCountNewerThanRoster,
					maxPlayers);

				const bool roomIsPublic = g_room.isPublic &&
				                          !g_room.inviteOnly &&
				                          !g_room.friendsOnly &&
				                          (g_room.visibility == BrawlOnlineCore::RoomVisibility::Public);
				picojson::object roomObj;
				roomObj["code"] = picojson::value(roomCode);
				roomObj["public"] = picojson::value(roomIsPublic);
				roomObj["players"] = picojson::value(static_cast<double>(curPlayers));
				roomObj["maxPlayers"] = picojson::value(static_cast<double>(maxPlayers));
				roomObj["teams"] = picojson::value(g_room.teams);
				if (!g_room.ruleset.code.empty())
					roomObj["ruleset"] = picojson::value(g_room.ruleset.code);
				root["room"] = picojson::value(roomObj);
			}
			else
			{
				root["room"] = picojson::value();
			}

			if (!inRoom && (searching || inMatch))
			{
				const char* queueStr = nullptr;
				switch (g_searchMode)
				{
				case BrawlOnlineCore::SearchMode::Unranked:
					queueStr = "unranked";
					break;
				case BrawlOnlineCore::SearchMode::Ranked:
					queueStr = "ranked";
					break;
				case BrawlOnlineCore::SearchMode::Twos:
				case BrawlOnlineCore::SearchMode::Teams:
				case BrawlOnlineCore::SearchMode::Party:
					queueStr = "twos";
					break;
				case BrawlOnlineCore::SearchMode::Direct:
				{
					const bool direct2v2 = g_directTeams || (g_directMaxPlayers >= 4u) ||
					                       (g_hasStoredAssignment && g_storedAssignment.teams_enabled && g_storedAssignment.num_players >= 4u);
					queueStr = direct2v2 ? "direct2v2" : "direct";
					break;
				}
				default:
					break;
				}
				if (queueStr && queueStr[0])
					root["queue"] = picojson::value(std::string(queueStr));
			}
			if (isDirectActive && !g_activeDirectCode.empty())
				root["directCode"] = picojson::value(g_activeDirectCode);

			if (inUnfinishedRankedSet)
			{
				root["rankedMatchId"] = picojson::value(g_rankedMatchId);
				root["rankedBeforeStageSelect"] = picojson::value(!g_rankedEnteredStageSelect);
				root["rankedGame1Live"] = picojson::value(g_rankedGame1Live);
				root["rankedGamesCompleted"] = picojson::value(static_cast<double>(g_rankedGamesCompleted));
			}

			if (g_room.set.active)
			{
				uint8_t localSide = 0u;
				if (g_room.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa &&
				    g_room.localSlot >= 0 && static_cast<size_t>(g_room.localSlot) < g_room.slots.size())
				{
					localSide = (g_room.slots[static_cast<size_t>(g_room.localSlot)].team == 1u) ? 1u : 0u;
				}
				else if (g_room.localSlot >= 0 && static_cast<uint8_t>(g_room.localSlot) == g_room.set.sideSlots[1])
				{
					localSide = 1u;
				}
				const uint8_t ownWins = g_room.set.score[localSide];
				const uint8_t oppWins = g_room.set.score[1u - localSide];
				root["setScore"] = picojson::value(std::to_string(ownWins) + "-" + std::to_string(oppWins));
			}
			root["pid"] = picojson::value(static_cast<double>(pid));
			{
				const bool onlineMatchActive = g_transport.IsConnected();
				const auto reportedOnlineDelay = ResolveReportedOnlineInputDelayForStatus(
					onlineMatchActive, g_transport.InputDelay());
				const auto onlinePol = g_transport.ActiveDelayPolicy();
				const int configuredOffline = g_offlineDelayPolicy.enabled
					? (g_offlineDelayPolicy.matchOnlineDelay
						? ComputeMatchedOnlineDelayFrames(onlinePol, g_lastOnlineDelayFrames)
						: std::clamp<int>(g_offlineDelayPolicy.explicitFrames, kMinInputDelayFrames, kMaxInputDelayFrames))
					: 0;
				const int effectiveOfflineNow = ComputeEffectiveOfflineDelayFrames(
					g_offlineDelayPolicy, onlinePol, g_lastOnlineDelayFrames, CurrentOfflineDelayRuntimeLocked());
				picojson::object delayObj;
				delayObj["current"] = reportedOnlineDelay.has_value()
					? picojson::value(static_cast<double>(*reportedOnlineDelay))
					: picojson::value(); // JSON null outside active online matches (BrawlOnline Rooms.cpp:1200)
				delayObj["offline"] = picojson::value(static_cast<double>(configuredOffline));
				delayObj["offlineNow"] = picojson::value(static_cast<double>(effectiveOfflineNow));
				delayObj["matchOnline"] = picojson::value(g_offlineDelayPolicy.matchOnlineDelay);
				if (!g_lastDelayIpcReqId.empty())
					delayObj["request"] = picojson::value(g_lastDelayIpcReqId);
				root["inputDelay"] = picojson::value(delayObj);
			}
			root["scene"] = picojson::value(g_currentScene);
			root["game"] = picojson::value(std::string("Smash4"));
			if (hasFocus)
				root["focused"] = picojson::value(isFocused);
			root["online"] = picojson::value(g_mmSock.IsOpen());
			root["mmHost"] = picojson::value(g_mmHost);
			root["mmPort"] = picojson::value(static_cast<double>(g_mmPort));
			root["mmPacketsSent"] = picojson::value(static_cast<double>(g_mmSock.TxCount()));
			root["mmPacketsReceived"] = picojson::value(static_cast<double>(g_mmSock.RxCount()));
			if (g_userIdentity.present)
			{
				picojson::object acc;
				acc["uid"] = picojson::value(g_userIdentity.uid_str);
				acc["displayName"] = picojson::value(g_userIdentity.display_name);
				acc["connectCode"] = picojson::value(g_userIdentity.connect_code);
				root["account"] = picojson::value(acc);
			}
			if (!g_lastIpcStatus.empty())
			{
				picojson::object lr;
				if (!g_lastIpcReqId.empty())
					lr["id"] = picojson::value(g_lastIpcReqId);
				lr["result"] = picojson::value(g_lastIpcStatus);
				lr["status"] = picojson::value(g_lastIpcStatus);
				if (!g_lastIpcMsg.empty())
					lr["message"] = picojson::value(g_lastIpcMsg);
				root["lastRequest"] = picojson::value(lr);
			}
			if (g_requestUpdateLatched)
			{
				root["requestUpdate"] = picojson::value(true);
				if (!g_requestUpdateVersion.empty())
					root["updateRequestedVersion"] = picojson::value(g_requestUpdateVersion);
			}
			if (g_activePlayInSwitch.has_value() && g_activePlayInSwitch->pending)
			{
				const auto& sw = *g_activePlayInSwitch;
				picojson::object swObj;
				if (!sw.id.empty())
					swObj["id"] = picojson::value(sw.id);
				swObj["targetManifestSha256"] = picojson::value(sw.target_manifest_hex);
				if (!sw.profile_id.empty())
					swObj["modId"] = picojson::value(sw.profile_id);
				if (!sw.mod_key.empty())
					swObj["modKey"] = picojson::value(sw.mod_key);
				if (!sw.profile_name.empty())
					swObj["modName"] = picojson::value(sw.profile_name);
				swObj["mode"] = picojson::value(sw.mode_name.empty() ? std::string("unranked") : sw.mode_name);
				if (!sw.opponent_tag.empty())
					swObj["opponentTag"] = picojson::value(sw.opponent_tag);
				if (!sw.opponent_code.empty())
					swObj["opponentCode"] = picojson::value(sw.opponent_code);
				swObj["holdSecs"] = picojson::value(static_cast<double>(sw.hold_secs > 0u ? sw.hold_secs : 120u));
				if (!sw.requested_at.empty())
					swObj["at"] = picojson::value(sw.requested_at);
				root["switchTo"] = picojson::value(swObj);
			}
			if (g_gcAdapterPollStatsProvider)
			{
				const auto gcStats = g_gcAdapterPollStatsProvider();
				if (gcStats.available)
				{
					picojson::object gcObj;
					gcObj["connected"] = picojson::value(gcStats.connected);
					const int quantizedHz = gcStats.connected
						? QuantizePollRateHzForStatus(gcStats.pollRateHz)
						: 0;
					gcObj["pollRateHz"] = quantizedHz > 0
						? picojson::value(static_cast<double>(quantizedHz))
						: picojson::value();
					if (gcStats.connected && gcStats.reducedRate)
						gcObj["reducedRate"] = picojson::value(true);
					if (!gcStats.connected && !gcStats.errorCode.empty())
					{
						gcObj["error"] = picojson::value(gcStats.errorCode);
						root["gcAdapterError"] = picojson::value(gcStats.errorCode);
					}
					root["gcAdapter"] = picojson::value(gcObj);
				}
			}

			const std::string payloadNoTs = picojson::value(root).serialize();
			if (!force && !focusPending && !focusChanged && payloadNoTs == g_lastStatusPayloadNoTs && (now - g_lastStatusWriteMs) < 2000u)
				return;
			g_lastStatusWriteMs = now;
			g_lastStatusPayloadNoTs = payloadNoTs;
			g_windowFocusIpc.hasWritten = hasFocus;
			g_windowFocusIpc.writtenFocused = isFocused;
			g_windowFocusIpc.flushPending.store(false, std::memory_order_release);
			root["updatedAt"] = picojson::value(FormatUtcIso8601Now());

			const std::filesystem::path finalPath = g_onlineDir / "game-status.json";
			std::string serialized = picojson::value(root).serialize();
			const bool inMatchNow = IsActiveMatchForNonBlockingIpcLocked();
			g_ipcDiskWorker.SetActiveMatch(inMatchNow);
			const bool runAsync = !forceSync && g_ipcDiskWorker.IsRunning() && (!force || inMatchNow);
			if (runAsync)
				g_ipcDiskWorker.EnqueueAsync(finalPath, std::move(serialized));
			else
				(void)g_ipcDiskWorker.WriteSync(finalPath, serialized);
		}

		void ApplyInputDelayIpcLocked(IpcClaimStatus claim, const std::string& raw)
		{
			if (claim == IpcClaimStatus::NotFound || claim == IpcClaimStatus::RetryLater)
				return;
			if (claim != IpcClaimStatus::Ok)
			{
				EmitLog(std::string("[ForGlory:IPC] rejected input-delay.json (") +
					(claim == IpcClaimStatus::Empty ? "empty payload" : "payload exceeds 8192 B") + ")");
				return;
			}

			picojson::value rootVal;
			if (!Hygiene::ValidateJsonNestingDepth(raw) ||
			    !picojson::parse(rootVal, raw).empty() || !rootVal.is<picojson::object>())
			{
				EmitLog("[ForGlory:IPC] rejected input-delay.json (malformed json)");
				return;
			}
			const auto& obj = rootVal.get<picojson::object>();
			auto getVal = [&](const char* k) -> const picojson::value* {
				const auto it = obj.find(k);
				return (it == obj.end()) ? nullptr : &it->second;
			};

			const auto* ver = getVal("version");
			const auto* id = getVal("id");
			if (!ver || !ver->is<double>() || ver->get<double>() != 1.0 ||
			    !id || !id->is<std::string>() || id->get<std::string>().empty() ||
			    id->get<std::string>().size() > 100u)
			{
				EmitLog("[ForGlory:IPC] rejected input-delay.json (invalid version or id)");
				return;
			}

			auto parseIntField = [&](const char* k, bool& badType) -> std::optional<int> {
				const auto* v = getVal(k);
				if (!v || v->is<picojson::null>())
					return std::nullopt;
				if (!v->is<double>())
				{
					badType = true;
					return std::nullopt;
				}
				const double d = v->get<double>();
				int parsedInt = 0;
				if (!Hygiene::TryDoubleToExactInt(d, parsedInt))
				{
					badType = true;
					return std::nullopt;
				}
				return parsedInt;
			};

			bool badType = false;
			const auto rawOnline = parseIntField("inputDelay", badType);
			const auto rawOffline = parseIntField("offlineDelay", badType);
			std::optional<bool> rawMatchOffline;
			if (const auto* mv = getVal("matchOfflineDelay"); mv && !mv->is<picojson::null>())
			{
				if (mv->is<bool>())
					rawMatchOffline = mv->get<bool>();
				else
					badType = true;
			}
			if (badType)
			{
				EmitLog("[ForGlory:IPC] rejected input-delay.json (invalid field type)");
				return;
			}

			const auto dec = ParseInputDelayIpcValues(rawOnline, rawOffline, rawMatchOffline);
			if (!dec.valid)
			{
				EmitLog("[ForGlory:IPC] rejected input-delay.json (values out of range or missing)");
				return;
			}

			const std::string& reqId = id->get<std::string>();
			if (reqId == g_lastDelayIpcReqId)
				return;
			g_lastDelayIpcReqId = reqId;
			if (dec.hasOnlineSetting)
			{
				g_transport.ConfigureDelayPolicy(dec.onlinePolicy);
				if (g_transport.IsConnected())
				{
					g_lastOnlineDelayFrames = std::clamp<int>(
						g_transport.InputDelay(), kMinInputDelayFrames, kMaxInputDelayFrames);
				}
			}
			if (dec.hasOfflineSetting)
				g_offlineDelayPolicy = dec.offlinePolicy;

			OfflineDelayChangedFn cb = nullptr;
			OfflineDelayPolicyConfig offCopy{};
			DelayPolicyConfig onCopy{};
			std::optional<int> lastOnCopy{};
			NotifyOfflineDelayPolicyChangedLocked(cb, offCopy, onCopy, lastOnCopy);
			WriteGameStatusLocked(true);
			if (cb)
				cb(offCopy, onCopy, lastOnCopy);
		}

		void PollInputDelayIpcLocked(bool force)
		{
			(void)force;
			if (g_onlineDir.empty())
				return;
			const std::filesystem::path ipcPath = g_onlineDir / "input-delay.json";
			std::string raw;
			const IpcClaimStatus claim = ClaimAndReadIpcFileUnlocked(ipcPath, "input-delay.json", 8192u, raw);
			ApplyInputDelayIpcLocked(claim, raw);
		}

		void ApplyMusicOffIpcLocked(IpcClaimStatus claim, const std::string& raw)
		{
			if (claim == IpcClaimStatus::NotFound || claim == IpcClaimStatus::RetryLater)
				return;
			if (claim != IpcClaimStatus::Ok)
			{
				EmitLog(std::string("[ForGlory:IPC] rejected music-off.json (") +
					(claim == IpcClaimStatus::Empty ? "empty payload" : "payload exceeds 8192 B") + ")");
				return;
			}
			smash4_online::plugins::MusicOffIpcPayload parsed{};
			if (!smash4_online::plugins::parse_music_off_ipc_json(raw, parsed))
			{
				EmitLog("[ForGlory:IPC] rejected music-off.json (malformed payload)");
				return;
			}
			if (parsed.id == g_lastMusicOffIpcReqId)
				return;
			g_lastMusicOffIpcReqId = parsed.id;
			const MuteMusicChangedFn cb = g_muteMusicChangedCb;
			if (cb)
				cb(parsed.music_off);
		}

		void PollMusicOffIpcLocked(bool force)
		{
			(void)force;
			if (g_onlineDir.empty())
				return;
			const std::filesystem::path ipcPath = g_onlineDir / "music-off.json";
			std::string raw;
			const IpcClaimStatus claim = ClaimAndReadIpcFileUnlocked(ipcPath, "music-off.json", 8192u, raw);
			ApplyMusicOffIpcLocked(claim, raw);
		}

		void ApplyChatAutoCloseIpcLocked(IpcClaimStatus claim, const std::string& raw)
		{
			if (claim == IpcClaimStatus::NotFound || claim == IpcClaimStatus::RetryLater)
				return;
			if (claim != IpcClaimStatus::Ok)
			{
				EmitLog(std::string("[ForGlory:IPC] rejected chat-autoclose.json (") +
					(claim == IpcClaimStatus::Empty ? "empty payload" : "payload exceeds 8192 B") + ")");
				return;
			}
			std::string reqId;
			bool autoClose = false;
			if (!ParseChatAutoCloseIpcJson(raw, reqId, autoClose))
			{
				EmitLog("[ForGlory:IPC] rejected chat-autoclose.json (malformed payload)");
				return;
			}
			if (reqId == g_lastChatAutoCloseIpcReqId)
				return;
			g_lastChatAutoCloseIpcReqId = reqId;
			const ChatAutoCloseChangedFn cb = g_chatAutoCloseChangedCb;
			if (cb)
				cb(autoClose);
		}

		void PollChatAutoCloseIpcLocked(bool force)
		{
			(void)force;
			if (g_onlineDir.empty())
				return;
			const std::filesystem::path ipcPath = g_onlineDir / "chat-autoclose.json";
			std::string raw;
			const IpcClaimStatus claim = ClaimAndReadIpcFileUnlocked(ipcPath, "chat-autoclose.json", 8192u, raw);
			ApplyChatAutoCloseIpcLocked(claim, raw);
		}

		void ApplyClipHotkeyIpcLocked(IpcClaimStatus claim, const std::string& raw)
		{
			if (claim == IpcClaimStatus::NotFound || claim == IpcClaimStatus::RetryLater)
				return;
			if (claim != IpcClaimStatus::Ok)
			{
				EmitLog(std::string("[ForGlory:IPC] rejected clip-hotkey.json (") +
					(claim == IpcClaimStatus::Empty ? "empty payload" : "payload exceeds 8192 B") + ")");
				return;
			}
			picojson::value root;
			const std::string parseErr = picojson::parse(root, raw);
			if (!parseErr.empty() || !root.is<picojson::object>())
			{
				EmitLog("[ForGlory:IPC] rejected clip-hotkey.json (malformed json)");
				return;
			}
			const auto& obj = root.get<picojson::object>();
			auto itV = obj.find("v");
			auto itId = obj.find("id");
			auto itEn = obj.find("enabled");
			auto itBtn = obj.find("buttons");
			if (itV == obj.end() || !itV->second.is<double>() || static_cast<int>(itV->second.get<double>()) != 1 ||
			    itId == obj.end() || !itId->second.is<std::string>() ||
			    itEn == obj.end() || !itEn->second.is<bool>() ||
			    itBtn == obj.end() || !itBtn->second.is<double>())
			{
				EmitLog("[ForGlory:IPC] rejected clip-hotkey.json (invalid schema)");
				return;
			}
			const std::string reqId = itId->second.get<std::string>();
			if (reqId.empty() || reqId.size() > 128u)
			{
				EmitLog("[ForGlory:IPC] rejected clip-hotkey.json (invalid id)");
				return;
			}
			if (reqId == g_lastClipHotkeyIpcReqId)
				return;
			const double rawBtn = itBtn->second.get<double>();
			if (!std::isfinite(rawBtn) || rawBtn < 0.0 || rawBtn > 65535.0)
			{
				EmitLog("[ForGlory:IPC] rejected clip-hotkey.json (buttons out of range)");
				return;
			}
			const uint16_t mask = static_cast<uint16_t>(static_cast<uint32_t>(rawBtn) & smash4_online::kClipBtnValidMask);
			if (!smash4_online::is_valid_clip_chord(mask))
			{
				EmitLog("[ForGlory:IPC] rejected clip-hotkey.json (empty or collides with LRAS)");
				return;
			}
			g_lastClipHotkeyIpcReqId = reqId;
			g_clipHotkeyConfig.enabled = itEn->second.get<bool>();
			g_clipHotkeyConfig.chord_mask = mask;
		}

		void PollClipHotkeyIpcLocked(bool force)
		{
			(void)force;
			if (g_onlineDir.empty())
				return;
			const std::filesystem::path ipcPath = g_onlineDir / "clip-hotkey.json";
			std::string raw;
			const IpcClaimStatus claim = ClaimAndReadIpcFileUnlocked(ipcPath, "clip-hotkey.json", 8192u, raw);
			ApplyClipHotkeyIpcLocked(claim, raw);
		}

		void ApplyInputDisplayIpcLocked(IpcClaimStatus claim, const std::string& raw)
		{
			if (claim == IpcClaimStatus::NotFound || claim == IpcClaimStatus::RetryLater)
				return;
			if (claim != IpcClaimStatus::Ok)
			{
				EmitLog(std::string("[ForGlory:IPC] rejected input-display.json (") +
					(claim == IpcClaimStatus::Empty ? "empty payload" : "payload exceeds 8192 B") + ")");
				return;
			}
			smash4_online::input_display::InputDisplayIpcPayload parsed{};
			if (!smash4_online::input_display::parse_ipc_json(raw, parsed))
			{
				EmitLog("[ForGlory:IPC] rejected input-display.json (malformed payload)");
				return;
			}
			if (!parsed.id.empty() && parsed.id == g_lastInputDisplayIpcReqId)
				return;
			if (!parsed.id.empty())
				g_lastInputDisplayIpcReqId = parsed.id;
			const InputDisplayChangedFn cb = g_inputDisplayChangedCb;
			if (cb)
				cb(parsed.config);
		}

		void PollInputDisplayIpcLocked(bool force)
		{
			(void)force;
			if (g_onlineDir.empty())
				return;
			const std::filesystem::path ipcPath = g_onlineDir / "input-display.json";
			std::string raw;
			const IpcClaimStatus claim = ClaimAndReadIpcFileUnlocked(
				ipcPath, "input-display.json", smash4_online::input_display::kMaxIpcJsonBytes, raw);
			ApplyInputDisplayIpcLocked(claim, raw);
		}

		void ApplyJoinRoomIpcLocked(bool isLegacy, IpcClaimStatus claim, const std::string& payload);

		void PollJoinRoomIpcLocked(bool force)
		{
			if (g_onlineDir.empty())
				return;

			// Always drain any payloads already claimed off-thread by IpcDiskWorker so nothing
			// claimed around a match -> menu transition is ever dropped.
			const auto backgroundItems = g_ipcDiskWorker.DrainClaimedIpc();
			for (const auto& item : backgroundItems)
			{
				switch (item.kind)
				{
				case BackgroundIpcKind::InputDelay:
					ApplyInputDelayIpcLocked(item.status, item.raw);
					break;
				case BackgroundIpcKind::MusicOff:
					ApplyMusicOffIpcLocked(item.status, item.raw);
					break;
				case BackgroundIpcKind::ChatAutoClose:
					ApplyChatAutoCloseIpcLocked(item.status, item.raw);
					break;
				case BackgroundIpcKind::ClipHotkey:
					ApplyClipHotkeyIpcLocked(item.status, item.raw);
					break;
				case BackgroundIpcKind::InputDisplay:
					ApplyInputDisplayIpcLocked(item.status, item.raw);
					break;
				case BackgroundIpcKind::JoinRoom:
					if (!g_offlineOnlyLaunch && !g_trainingModpackLaunch &&
					    !ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
					{
						ApplyJoinRoomIpcLocked(item.isLegacy, item.status, item.raw);
					}
					break;
				}
			}

			const bool inMatchNow = IsActiveMatchForNonBlockingIpcLocked();
			g_ipcDiskWorker.SetActiveMatch(inMatchNow);
			if (!force && inMatchNow && g_ipcDiskWorker.IsRunning())
			{
				// Active match with background IpcDiskWorker running: zero filesystem stat/read
				// syscalls on the PPC game thread or under Detail::g_mtx (#611).
				return;
			}

			const uint64_t now = MonotonicNowMs();
			if (!force && (now - g_lastIpcPollMs) < 150u)
				return;
			g_lastIpcPollMs = now;
			PollInputDelayIpcLocked(force);
			PollMusicOffIpcLocked(force);
			PollChatAutoCloseIpcLocked(force);
			PollClipHotkeyIpcLocked(force);
			PollInputDisplayIpcLocked(force);
			if (g_offlineOnlyLaunch || g_trainingModpackLaunch ||
			    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			{
				return;
			}
			if (!inMatchNow)
				(void)g_searchGames.reload_if_due(now);

			std::error_code ec;
			std::filesystem::path ipcPath = g_onlineDir / "join-room.json";
			bool isLegacy = false;
			if (!std::filesystem::is_regular_file(ipcPath, ec))
			{
				ipcPath = g_onlineDir / "room-request.json";
				isLegacy = true;
				if (!std::filesystem::is_regular_file(ipcPath, ec))
					return;
			}

			std::string payload;
			const IpcClaimStatus claim = ClaimAndReadIpcFileUnlocked(
				ipcPath,
				isLegacy ? "room-request.json" : "join-room.json",
				32768u,
				payload);
			ApplyJoinRoomIpcLocked(isLegacy, claim, payload);
		}

		void ApplyJoinRoomIpcLocked(bool isLegacy, IpcClaimStatus claim, const std::string& payload)
		{
			if (claim != IpcClaimStatus::Ok)
			{
				if (claim == IpcClaimStatus::Empty || claim == IpcClaimStatus::TooLarge)
				{
					EmitLog(std::string("[ForGlory:IPC] rejected ") +
						(isLegacy ? "room-request.json" : "join-room.json") + " (" +
						(claim == IpcClaimStatus::Empty ? "empty payload" : "payload exceeds 32768 B") + ")");
				}
				return;
			}

			picojson::value root;
			if (!Hygiene::ValidateJsonNestingDepth(payload) ||
			    !picojson::parse(root, payload).empty() || !root.is<picojson::object>())
			{
				g_lastIpcReqId.clear();
				g_lastIpcStatus = "failed";
				g_lastIpcMsg = "malformed json";
				WriteGameStatusLocked(true);
				return;
			}

			const auto& obj = root.get<picojson::object>();
			auto getStr = [&](const char* k) -> std::string {
				auto it = obj.find(k);
				return (it != obj.end() && it->second.is<std::string>()) ? TrimAscii(it->second.get<std::string>()) : std::string{};
			};
			auto getBool = [&](const char* k, bool def) -> bool {
				auto it = obj.find(k);
				return (it != obj.end() && it->second.is<bool>()) ? it->second.get<bool>() : def;
			};
			auto getU8 = [&](const char* k, uint8_t def) -> uint8_t {
				auto it = obj.find(k);
				if (it != obj.end() && it->second.is<double>())
				{
					const double v = it->second.get<double>();
					if (std::isfinite(v) && v >= 0.0 && v <= 255.0)
						return static_cast<uint8_t>(v);
				}
				return def;
			};

			const std::string reqId = getStr("id");
			g_seenLauncherIpcThisRun = true;
			g_lastIpcReqId = reqId;

			// Reject stale join-room.json files (createdAt older than 120s) so an abandoned
			// launch attempt never replays an old room on a subsequent plain Play launch.
			auto parseCreatedAtEpochMs = [](const picojson::value& v, int64_t& outMs) -> bool {
				if (v.is<double>())
				{
					const double d = v.get<double>();
					if (!std::isfinite(d))
						return false;
					if (d > 1.0e12 && d < 1.0e15)
					{
						outMs = static_cast<int64_t>(d);
						return true;
					}
					if (d > 1.0e9 && d < 1.0e12)
					{
						outMs = static_cast<int64_t>(d * 1000.0);
						return true;
					}
					return false;
				}
				if (!v.is<std::string>())
					return false;
				const std::string& s = v.get<std::string>();
				int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
				const int n = std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc);
				if (n < 6 || yr < 2020 || yr > 2200 || mo < 1 || mo > 12 || dy < 1 || dy > 31 ||
				    hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0 || sc > 60)
					return false;
				int ms = 0;
				if (const size_t dotPos = s.find('.'); dotPos != std::string::npos)
				{
					int scale = 100;
					for (size_t idx = dotPos + 1; idx < s.size() && scale >= 1; ++idx)
					{
						const unsigned char ch = static_cast<unsigned char>(s[idx]);
						if (ch < '0' || ch > '9')
							break;
						ms += static_cast<int>(ch - '0') * scale;
						scale /= 10;
					}
				}
				int y = yr - (mo <= 2 ? 1 : 0);
				const int era = (y >= 0 ? y : y - 399) / 400;
				const unsigned yoe = static_cast<unsigned>(y - era * 400);
				const unsigned doy = (153u * static_cast<unsigned>(mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(dy) - 1u;
				const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
				const int64_t days = static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
				const int64_t secs = days * 86400LL + static_cast<int64_t>(hr) * 3600LL + static_cast<int64_t>(mn) * 60LL + static_cast<int64_t>(sc);
				outMs = secs * 1000LL + static_cast<int64_t>(std::clamp(ms, 0, 999));
				return true;
			};
			if (auto it = obj.find("createdAt"); it != obj.end())
			{
				int64_t createdAtMs = 0;
				if (parseCreatedAtEpochMs(it->second, createdAtMs))
				{
					constexpr int64_t kJoinRoomIpcTtlMs = 120'000;
					const int64_t nowEpochMs = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::system_clock::now().time_since_epoch()).count();
					if (nowEpochMs > createdAtMs + kJoinRoomIpcTtlMs)
					{
						g_lastIpcStatus = "expired";
						g_lastIpcMsg = "stale join-room request expired";
						WriteGameStatusLocked(true);
						return;
					}
				}
			}

			std::string targetManifestHex = getStr("targetManifestSha256");
			if (targetManifestHex.empty())
				targetManifestHex = getStr("manifestSha256");
			if (!targetManifestHex.empty())
			{
				std::array<uint8_t, 32> wanted{};
				if (!ParseHexSha256(targetManifestHex, wanted) || wanted != g_activeManifestSha256)
				{
					const std::string activeHex = BytesToHexLower(g_activeManifestSha256.data(), g_activeManifestSha256.size());
					EmitLog("[ForGlory:IPC] refused req=" + reqId + " (mod manifest mismatch: want=" +
						targetManifestHex.substr(0, 12) + " active=" + activeHex.substr(0, 12) + ")");
					g_lastIpcStatus = "refused";
					g_lastIpcMsg = "mod manifest mismatch";
					WriteGameStatusLocked(true);
					return;
				}
			}

			if (g_transport.IsConnected() || HasActiveUnfinishedRankedSetLocked())
			{
				const bool matchConnected = g_transport.IsConnected();
				if (!matchConnected)
				{
					EmitLog("[ForGlory:IPC] refused req=" + reqId +
						" (unfinished Ranked Bo3 set active, matchId=" + g_rankedMatchId + ")");
				}
				g_lastIpcStatus = "refused";
				g_lastIpcMsg = matchConnected ? "match already in progress" : "ranked set in progress";
				WriteGameStatusLocked(true);
				return;
			}

			const std::string kind = ToLowerAscii(getStr("kind"));
			const std::string action = ToLowerAscii(getStr("action"));
			const std::string code = getStr("code");
			const std::string connectCode = getStr("connectCode");
			const std::string queueName = getStr("queue");
			const bool pairedFlag = getBool("paired", false);
			const std::string modeStr = ToLowerAscii(getStr("mode"));
			auto objectRequestsTeams = [](const picojson::object& rObj) -> bool {
				auto checkObj = [](const picojson::object& o) -> bool {
					for (const char* key : { "teams", "doubles", "teamBattle", "team_battle" })
					{
						if (auto it = o.find(key); it != o.end() && it->second.is<bool>() && it->second.get<bool>())
							return true;
					}
					for (const char* key : { "mode", "format" })
					{
						if (auto it = o.find(key); it != o.end() && it->second.is<std::string>())
						{
							const std::string v = ToLowerAscii(TrimAscii(it->second.get<std::string>()));
							if (v == "2v2" || v == "teams" || v == "doubles" || v == "doubles_2v2")
								return true;
						}
					}
					return false;
				};
				if (checkObj(rObj))
					return true;
				if (auto rit = rObj.find("rules"); rit != rObj.end() && rit->second.is<picojson::object>())
				{
					if (checkObj(rit->second.get<picojson::object>()))
						return true;
				}
				return false;
			};
			bool rulesetDataRequestsTeams = false;
			if (auto rdit = obj.find("rulesetData"); rdit != obj.end() && rdit->second.is<picojson::object>())
				rulesetDataRequestsTeams = objectRequestsTeams(rdit->second.get<picojson::object>());
			if (!rulesetDataRequestsTeams)
			{
				if (auto rit = obj.find("ruleset"); rit != obj.end() && rit->second.is<picojson::object>())
					rulesetDataRequestsTeams = objectRequestsTeams(rit->second.get<picojson::object>());
			}
			const bool teamsRequested = getBool("teams", false) || getBool("doubles", false) ||
			                            getBool("teamBattle", false) || getBool("team_battle", false) ||
			                            modeStr == "2v2" || modeStr == "teams" || modeStr == "doubles" ||
			                            rulesetDataRequestsTeams;
			const bool teamAttackRequested = getBool("teamAttack", true);
			const uint8_t defaultMaxPlayers = teamsRequested ? 4u : 2u;
			uint8_t maxPlayers = std::clamp<uint8_t>(
				getU8("maxPlayers", getU8("max_players", defaultMaxPlayers)), 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
			if (teamsRequested && maxPlayers < 4u)
				maxPlayers = 4u;
			if (teamsRequested && (maxPlayers % 2u) != 0u)
				maxPlayers = std::min<uint8_t>(static_cast<uint8_t>(maxPlayers + 1u), static_cast<uint8_t>(wiiunet::kMaxPlayers));
			const uint8_t defaultMinPlayers = (maxPlayers > 4u)
				? maxPlayers
				: (teamsRequested ? 4u : 2u);
			const uint8_t minPlayers = std::clamp<uint8_t>(
				getU8("minPlayers", getU8("min_players", defaultMinPlayers)), 2u, maxPlayers);
			const bool isPrivate = !getBool("public", true) || getBool("private", false) || getBool("isPrivate", false);
			const bool explicitPublic = (obj.find("public") != obj.end() && obj.at("public").is<bool>() && obj.at("public").get<bool>()) &&
			                            !getBool("private", false) && !getBool("isPrivate", false);
			if (auto it = obj.find("relayOnly"); it != obj.end() && it->second.is<bool>())
				g_relayOnly = it->second.get<bool>();

			const JoinRoomIpcPlan plan = ClassifyJoinRoomIpcPayload(
				kind, action, code, connectCode, queueName, pairedFlag);

			std::string err;
			bool ok = false;

			if (plan.dispatch == JoinRoomIpcDispatchKind::CreateRoom)
			{
				g_pairedRequeueActive = false;
				g_pairedOpponentTag.clear();
				g_room.launcherDirectPaired = false;
				g_room.launcherDirectOpponentTag.clear();
				ClearPlayInSwitchLocked();
				std::string roomCode = plan.code;
				if (roomCode.empty())
					roomCode = smash4_online::generate_room_code(MonotonicNowMs() ^ g_clientId);
				g_handoverConsumed = false;
				g_hasStoredAssignment = false;
				g_hasStoredHandoverPlan = false;
				g_sharedMmGameplayPort = 0u;
				(void)g_mmSock.EnsureOpen();
				PrepareNatAndIpv6ForMmLocked(NatTraversal::kPreMmNatHeadstartMs);
				if (g_mmClient.state() != smash4_online::MatchmakingState::kIdle)
					g_mmClient.reset();
				ConfigureMmClientLocked();
				{
					smash4_online::MatchmakingClientConfig rcfg = g_mmClient.config();
					rcfg.teams_enabled = teamsRequested;
					rcfg.preferred_team_id = teamsRequested ? 0u : smash4_online::kMatchNoTeam;
					g_mmClient.configure(rcfg);
				}
				g_directAutoCreatePending = false;
				g_activeDirectCode.clear();
				const uint8_t roomCapacity = std::clamp<uint8_t>(maxPlayers, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
				ok = g_mmClient.create_room(roomCode, roomCapacity, isPrivate, &err);
				if (ok)
				{
					g_room.isPublic = !isPrivate;
					g_room.visibility = isPrivate ? BrawlOnlineCore::RoomVisibility::Private : BrawlOnlineCore::RoomVisibility::Public;
					g_room.friendsOnly = false;
					g_room.inviteOnly = false;
					g_room.teams = teamsRequested;
					g_room.teamsMode = teamsRequested ? BrawlOnlineCore::RoomTeamsMode::Teams : BrawlOnlineCore::RoomTeamsMode::Ffa;
					g_room.teamColors = teamsRequested;
					InitRoomSlotsLocked(maxPlayers, true, g_mmClient.room_code().empty() ? roomCode : g_mmClient.room_code());
					g_roomLobbySync.BeginPending(RoomLobbySyncState::PendingOp::Create, MonotonicNowMs());
					g_room.rules.teamAttack = teamAttackRequested;
					const std::string rotSlug = getStr("rotationPolicy");
					smash4_online::RoomRotationMode parsedRot = smash4_online::RoomRotationMode::kManual;
					if (!rotSlug.empty() && smash4_online::parse_room_rotation_mode_slug(rotSlug, parsedRot))
					{
						const uint8_t reqCap = getU8("activeSeatCap", 0u);
						const uint8_t reqStreak = getU8("maxWinStreak", 0u);
						StagePendingRoomRotationConfigLocked(
							static_cast<uint8_t>(parsedRot), reqCap, reqStreak);
					}
					// Pre-staged custom ruleset from launcher (inline rulesetData/ruleset JSON object,
					// safe rulesetPath inside onlineDir, or ruleset/rulesetCode lookup in mod-separated store).
					bool appliedRuleset = false;
					if (auto rdit = obj.find("rulesetData"); rdit != obj.end() && rdit->second.is<picojson::object>())
					{
						appliedRuleset = ApplyRulesetJsonLocked(rdit->second.serialize());
					}
					if (!appliedRuleset)
					{
						if (auto rit = obj.find("ruleset"); rit != obj.end() && rit->second.is<picojson::object>())
						{
							appliedRuleset = ApplyRulesetJsonLocked(rit->second.serialize());
						}
					}
					if (!appliedRuleset)
					{
						const std::string rsPathStr = getStr("rulesetPath");
						if (!rsPathStr.empty() && rsPathStr.find("..") == std::string::npos &&
						    rsPathStr[0] != '/' && rsPathStr[0] != '\\' && rsPathStr.find(':') == std::string::npos)
						{
							const std::filesystem::path fullRs = g_onlineDir / rsPathStr;
							std::error_code rsEc;
							if (std::filesystem::is_regular_file(fullRs, rsEc))
							{
								std::ifstream rsf(fullRs, std::ios::in | std::ios::binary);
								if (rsf.is_open())
								{
									std::ostringstream rss;
									rss << rsf.rdbuf();
									appliedRuleset = ApplyRulesetJsonLocked(rss.str());
								}
							}
						}
					}
					if (!appliedRuleset)
					{
						std::string rsCode = getStr("rulesetCode");
						if (rsCode.empty())
							rsCode = getStr("ruleset_code");
						if (rsCode.empty())
							rsCode = getStr("ruleset");
						if (!rsCode.empty())
							appliedRuleset = ApplyRoomRulesetCodeLocked(rsCode);
					}
					// Keep interactive Rooms (both FFA and Teams, including 4P+/6P/8P) on Room CSS
					// until the Host explicitly starts once players are ready, so Guests can set
					// team colors and pick fighters instead of launching immediately as default
					// Mario. Auto-start only when explicitly requested via autoStart=true.
					const bool autoStartRoom = getBool("autoStart", false);
					g_ipcAutoStartRoomHost = autoStartRoom;
					g_ipcExpectedMinPlayers = minPlayers;
					g_roomMatchStartRequested = autoStartRoom;
					g_roomCreatedAtMs = MonotonicNowMs();
					g_lastRoomStartTryMs = 0u;
					++g_room.launcherCreateSeq;
					FlushAndPumpMmLocked();
					EmitLog("[ForGlory:IPC] create_room(code=" + g_room.code + ", maxP=" + std::to_string(maxPlayers) +
						", teams=" + std::to_string(teamsRequested ? 1 : 0) +
						", ruleset=" + (appliedRuleset ? g_room.ruleset.code : std::string("default")) +
						", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::JoinRoom)
			{
				g_pairedRequeueActive = false;
				g_pairedOpponentTag.clear();
				g_room.launcherDirectPaired = false;
				g_room.launcherDirectOpponentTag.clear();
				ClearPlayInSwitchLocked();
				std::string norm;
				if (!smash4_online::normalize_room_code(plan.code, norm))
					norm = plan.code;
				g_handoverConsumed = false;
				g_hasStoredAssignment = false;
				g_hasStoredHandoverPlan = false;
				g_sharedMmGameplayPort = 0u;
				(void)g_mmSock.EnsureOpen();
				PrepareNatAndIpv6ForMmLocked(NatTraversal::kPreMmNatHeadstartMs);
				if (g_mmClient.state() != smash4_online::MatchmakingState::kIdle)
					g_mmClient.reset();
				ConfigureMmClientLocked();
				{
					smash4_online::MatchmakingClientConfig rcfg = g_mmClient.config();
					rcfg.teams_enabled = teamsRequested;
					rcfg.preferred_team_id = smash4_online::kMatchNoTeam;
					g_mmClient.configure(rcfg);
				}
				g_directAutoCreatePending = false;
				g_activeDirectCode.clear();
				g_ipcAutoStartRoomHost = false;
				g_ipcExpectedMinPlayers = minPlayers;
				g_roomMatchStartRequested = false;
				ok = g_mmClient.join_room(norm, &err);
				if (ok)
				{
					// Fail closed on guest room join unless the IPC request explicitly tagged a public room,
					// so a guest joining a private room by code never leaks a Discord Join button.
					g_room.isPublic = explicitPublic;
					g_room.visibility = explicitPublic ? BrawlOnlineCore::RoomVisibility::Public : BrawlOnlineCore::RoomVisibility::Private;
					g_room.friendsOnly = false;
					g_room.inviteOnly = false;
					g_room.teams = teamsRequested;
					g_room.teamsMode = teamsRequested ? BrawlOnlineCore::RoomTeamsMode::Teams : BrawlOnlineCore::RoomTeamsMode::Ffa;
					g_room.teamColors = teamsRequested;
					InitRoomSlotsLocked(maxPlayers, false, norm);
					g_roomLobbySync.BeginPending(RoomLobbySyncState::PendingOp::Join, MonotonicNowMs());
					++g_room.launcherJoinSeq;
					FlushAndPumpMmLocked();
					EmitLog("[ForGlory:IPC] join_room(code=" + norm + ", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::Direct)
			{
				g_pairedRequeueActive = false;
				g_pairedOpponentTag.clear();
				g_room.launcherDirectPaired = false;
				g_room.launcherDirectOpponentTag.clear();
				ClearPlayInSwitchLocked();
				const std::string normCode = smash4_online::persistence::normalize_connect_code(plan.code);
				const uint8_t rawDirectMaxP = getU8("maxPlayers", getU8("max_players", teamsRequested ? 4u : 2u));
				const bool directTeams = teamsRequested || (rawDirectMaxP >= 4u);
				const uint8_t directMaxP = directTeams ? 4u : 2u;
				const uint8_t rawTeamId = getU8("teamId", getU8("team_id", smash4_online::kMatchNoTeam));
				const uint8_t directTeamId = (rawTeamId <= 1u) ? rawTeamId : smash4_online::kMatchNoTeam;
				g_directMaxPlayers = directMaxP;
				g_directTeams = directTeams;
				g_directTeamId = directTeamId;
				g_room.launcherDirectQueue = 0u;
				g_room.launcherDirectMaxPlayers = directMaxP;
				g_room.launcherDirectTeams = directTeams;
				g_room.launcherDirectTeamId = directTeamId;
				g_room.launcherDirectCode = normCode;
				++g_room.launcherDirectSeq;
				ok = true;
				EmitLog("[ForGlory:IPC] direct(code=" + normCode + ", maxP=" + std::to_string(directMaxP) +
					", teams=" + std::to_string(directTeams ? 1 : 0) +
					", teamId=" + std::to_string(directTeamId) + ")");
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::Queue)
			{
				const auto pol = ResolveEffectiveQueueGatePolicy(
					g_activeManifestSha256, nullptr, GetLocalUnownedDlcStageMask());
				const bool isRankedToken = IsRankedQueueToken(plan.queueToken);
				if (isRankedToken)
				{
					std::string gateNotice;
					if (!smash4_online::evaluate_ranked_dlc_gate(true, pol.has_full_ranked_dlc, gateNotice))
					{
						g_lastIpcStatus = "refused";
						g_lastIpcMsg = gateNotice;
						PushPendingIpcPopupNoticeLocked(gateNotice);
						WriteGameStatusLocked(true);
						EmitLog("[ForGlory:IPC] Refused ranked queue '" + plan.queueToken + "' (missing DLC): " + gateNotice);
						return;
					}
					if (!smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kRanked1v1, pol, gateNotice))
					{
						g_lastIpcStatus = "refused";
						g_lastIpcMsg = gateNotice;
						PushPendingIpcPopupNoticeLocked(gateNotice);
						WriteGameStatusLocked(true);
						EmitLog("[ForGlory:IPC] Refused ranked queue '" + plan.queueToken + "': " + gateNotice);
						return;
					}
				}
				smash4_online::MatchQueueMode qmode = smash4_online::MatchQueueMode::kForGlory1v1;
				uint8_t defMax = 2u;
				if (ParseQueueModeFromName(plan.queueToken, qmode, defMax))
				{
					std::string gateNotice;
					if (!smash4_online::evaluate_wave1_queue_gate(qmode, pol, gateNotice))
					{
						g_lastIpcStatus = "refused";
						g_lastIpcMsg = gateNotice;
						PushPendingIpcPopupNoticeLocked(gateNotice);
						WriteGameStatusLocked(true);
						EmitLog("[ForGlory:IPC] Refused queue '" + plan.queueToken + "': " + gateNotice);
						return;
					}
					const bool isPairedSwitch = pairedFlag || plan.paired;
					const std::string oppTag = isPairedSwitch ? getStr("opponentTag") : std::string{};
					bool autoQueueOptIn = isPairedSwitch || getBool("autoQueue", false);
					if (!autoQueueOptIn)
					{
#if defined(_WIN32)
						char* envBuf = nullptr;
						size_t envLen = 0u;
						if (_dupenv_s(&envBuf, &envLen, "SM4SHNET_AUTO_QUEUE") == 0 && envBuf)
						{
							autoQueueOptIn = (envBuf[0] == '1' && envBuf[1] == '\0');
							std::free(envBuf);
						}
#else
						if (const char* envAutoQueue = std::getenv("SM4SHNET_AUTO_QUEUE"))
							autoQueueOptIn = (envAutoQueue[0] == '1' && envAutoQueue[1] == '\0');
#endif
					}
					ClearPlayInSwitchLocked();
					g_pairedRequeueActive = isPairedSwitch;
					g_pairedOpponentTag = oppTag;
					g_room.launcherDirectPaired = isPairedSwitch;
					g_room.launcherDirectOpponentTag = oppTag;
					g_room.launcherDirectCode.clear();
					uint8_t queueCode = 1u;
					if (qmode == smash4_online::MatchQueueMode::kRanked1v1)
						queueCode = 2u;
					else if (qmode == smash4_online::MatchQueueMode::kForGloryTeam ||
					         qmode == smash4_online::MatchQueueMode::kForFunTeam)
						queueCode = 3u;
					g_room.launcherDirectQueue =
						static_cast<uint8_t>(queueCode | (autoQueueOptIn ? ForGloryOnline::kLauncherDirectQueueAutoQueueBit : 0u));
					++g_room.launcherDirectSeq;
					ok = true;
					EmitLog("[ForGlory:IPC] queue(mode=" + std::string(smash4_online::queue_mode_name(qmode)) +
						", autoQueue=" + std::string(autoQueueOptIn ? "1" : "0") +
						", paired=" + std::string(isPairedSwitch ? "1" : "0") +
						", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
				else
				{
					err = "unknown queue mode";
				}
			}
			else
			{
				err = (kind == "queue") ? "unknown queue mode" : "unsupported join-room kind";
			}

			g_lastIpcStatus = ok ? "accepted" : "failed";
			g_lastIpcMsg = ok ? std::string{} : err;
			WriteGameStatusLocked(true);
		}
	} // namespace Detail

	void PollLauncherIpcNow()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized)
			return;
		Detail::PollJoinRoomIpcLocked(true);
		Detail::FlushAndPumpMmLocked();
	}

	void SetLocalUnownedDlcStageMask(uint8_t unownedMask) noexcept
	{
		Detail::g_localUnownedDlcStageMask.store(unownedMask, std::memory_order_release);
	}

	uint8_t GetLocalUnownedDlcStageMask() noexcept
	{
		return Detail::g_localUnownedDlcStageMask.load(std::memory_order_acquire);
	}

	bool ConsumePendingIpcPopupNotice(std::string& outNotice)
	{
		outNotice.clear();
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_pendingIpcPopupNotice.empty())
			return false;
		outNotice = std::move(Detail::g_pendingIpcPopupNotice);
		Detail::g_pendingIpcPopupNotice.clear();
		return true;
	}

	bool AtomicWriteFileBytes(const std::filesystem::path& finalPath, std::string_view content)
	{
		if (finalPath.empty())
			return false;

		std::error_code ec;
		const std::filesystem::path parentDir = finalPath.parent_path();
		if (!parentDir.empty())
			std::filesystem::create_directories(parentDir, ec);

		static std::atomic<uint64_t> s_atomicWriteSeq{ 0u };
		const uint64_t seq = s_atomicWriteSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
#if defined(_WIN32)
		const int pid = _getpid();
#else
		const int pid = static_cast<int>(getpid());
#endif
		std::filesystem::path tmpPath = finalPath;
		tmpPath += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);

		{
			std::ofstream out(tmpPath, std::ios::out | std::ios::binary | std::ios::trunc);
			if (!out.is_open())
				return false;
			if (!content.empty())
				out.write(content.data(), static_cast<std::streamsize>(content.size()));
			out.flush();
			if (!out.good())
			{
				out.close();
				std::error_code rmEc;
				std::filesystem::remove(tmpPath, rmEc);
				return false;
			}
			out.close();
			if (out.fail())
			{
				std::error_code rmEc;
				std::filesystem::remove(tmpPath, rmEc);
				return false;
			}
		}

#if defined(_WIN32)
		const std::wstring wTmp = tmpPath.wstring();
		const std::wstring wFinal = finalPath.wstring();
		// Prefer Windows 10 1709+ NTFS POSIX atomic rename (FileRenameInfoEx +
		// FILE_RENAME_FLAG_POSIX_SEMANTICS) so replacement succeeds immediately even
		// while Electron/libuv holds an open FILE_SHARE_DELETE read handle.
		// Fall back cleanly to MoveFileExW(MOVEFILE_REPLACE_EXISTING) on non-NTFS volumes.
		bool replaced = false;
		{
			HANDLE hTmp = ::CreateFileW(
				wTmp.c_str(),
				DELETE | SYNCHRONIZE,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			if (hTmp != INVALID_HANDLE_VALUE)
			{
				const size_t nameBytes = wFinal.size() * sizeof(wchar_t);
				const size_t infoBytes = sizeof(FILE_RENAME_INFO) + nameBytes;
				std::vector<uint8_t> buf(infoBytes, 0u);
				auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
				info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
				info->RootDirectory = nullptr;
				info->FileNameLength = static_cast<DWORD>(nameBytes);
				std::memcpy(info->FileName, wFinal.c_str(), nameBytes);
				if (::SetFileInformationByHandle(
				        hTmp,
				        FileRenameInfoEx,
				        info,
				        static_cast<DWORD>(infoBytes)) != 0)
				{
					replaced = true;
				}
				::CloseHandle(hTmp);
			}
		}
		if (!replaced)
		{
			replaced = (::MoveFileExW(wTmp.c_str(), wFinal.c_str(), MOVEFILE_REPLACE_EXISTING) != 0);
		}
		if (replaced)
			return true;
		std::error_code rmEc;
		std::filesystem::remove(tmpPath, rmEc);
		return false;
#else
		if (::rename(tmpPath.c_str(), finalPath.c_str()) == 0)
			return true;
		std::error_code rmEc;
		std::filesystem::remove(tmpPath, rmEc);
		return false;
#endif
	}

	void WriteGameStatusNow()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized)
			return;
		Detail::WriteGameStatusLocked(true, /*forceSync=*/true);
	}

	void SetCurrentSceneName(const std::string& sceneName)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_currentScene != sceneName)
		{
			Detail::g_currentScene = sceneName;
			if (Detail::g_initialized)
				Detail::WriteGameStatusLocked(true);
		}
	}

	std::string GetLastIpcStatus()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_lastIpcStatus;
	}

	void GetActiveMmEndpoint(std::string& hostOut, uint16_t& portOut)
	{
		std::lock_guard lk(Detail::g_mtx);
		hostOut = Detail::g_mmHost;
		portOut = Detail::g_mmPort;
	}
} // namespace ForGloryOnline::CoreBackend
