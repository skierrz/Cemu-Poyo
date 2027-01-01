#pragma once

// Standalone stability, latency hygiene, mutual-ACK teardown, and opt-in
// cosmetic port-color sync helpers for 4Glory Cemu-Poyo online netplay.
//
// Zero dependency on CemuCafe, wxWidgets, or renderer headers so both the
// main Cemu build and standalone unit test executables share exact logic.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ForGloryOnline::Hygiene
{
	// =========================================================================
	// 1. HDD Keep-Awake Background Pulse (Brawl Online bug #947)
	// =========================================================================
	// Periodically reads one 4 KiB page-aligned block of the mounted game file
	// past the OS file cache at a random offset during active matches so
	// secondary laptop HDDs never spin down mid-match and stall audio/stage I/O.
	// Runs on a detached worker thread so a stalled drive never blocks match
	// teardown or shutdown.

	inline constexpr uint32_t kDriveKeepAwakeBlockBytes = 4096u;
	inline constexpr uint32_t kDriveKeepAwakeDefaultIntervalMs = 10000u;
	inline constexpr uint64_t kDriveKeepAwakeSlowReadUs = 1'000'000ull;

	inline std::filesystem::path ResolveKeepAwakeFilePath(const std::filesystem::path& targetPath) noexcept
	{
		if (targetPath.empty())
			return {};

		std::error_code ec;
		if (std::filesystem::is_regular_file(targetPath, ec) && !ec)
		{
			const auto sz = std::filesystem::file_size(targetPath, ec);
			if (!ec && sz >= kDriveKeepAwakeBlockBytes)
				return targetPath;
			return {};
		}

		if (!std::filesystem::is_directory(targetPath, ec) || ec)
			return {};

		// Extracted Wii U title folder: prefer large Smash 4 data archives or RPX.
		static constexpr const char* kPreferredRelPaths[] = {
			"content/dt00",
			"content/dt01",
			"code/cross_f.rpx",
			"content/ls",
		};
		for (const char* rel : kPreferredRelPaths)
		{
			const std::filesystem::path candidate = targetPath / rel;
			ec.clear();
			if (std::filesystem::is_regular_file(candidate, ec) && !ec)
			{
				const auto sz = std::filesystem::file_size(candidate, ec);
				if (!ec && sz >= kDriveKeepAwakeBlockBytes)
					return candidate;
			}
		}

		// Mod/game-agnostic fallback: scan top entries of content/, code/, and root.
		const std::array<std::filesystem::path, 3> scanDirs = {
			targetPath / "content",
			targetPath / "code",
			targetPath,
		};
		for (const auto& dir : scanDirs)
		{
			ec.clear();
			if (!std::filesystem::is_directory(dir, ec) || ec)
				continue;
			size_t inspected = 0u;
			for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
			{
				if (ec || inspected++ >= 64u)
					break;
				std::error_code fEc;
				if (entry.is_regular_file(fEc) && !fEc)
				{
					const auto sz = entry.file_size(fEc);
					if (!fEc && sz >= kDriveKeepAwakeBlockBytes)
						return entry.path();
				}
			}
		}
		return {};
	}

	class UncachedBlockReader
	{
	public:
		UncachedBlockReader() = default;
		UncachedBlockReader(const UncachedBlockReader&) = delete;
		UncachedBlockReader& operator=(const UncachedBlockReader&) = delete;

		~UncachedBlockReader()
		{
			Close();
		}

		void Close() noexcept
		{
#if defined(_WIN32)
			if (m_handle != INVALID_HANDLE_VALUE)
			{
				::CloseHandle(m_handle);
				m_handle = INVALID_HANDLE_VALUE;
			}
			if (m_buffer != nullptr)
			{
				::VirtualFree(m_buffer, 0, MEM_RELEASE);
				m_buffer = nullptr;
			}
#else
			if (m_fd >= 0)
			{
				::close(m_fd);
				m_fd = -1;
			}
			if (m_buffer != nullptr)
			{
				std::free(m_buffer);
				m_buffer = nullptr;
			}
#endif
			m_size = 0ull;
		}

		bool Open(const std::filesystem::path& filePath) noexcept
		{
			Close();
			if (filePath.empty())
				return false;
#if defined(_WIN32)
			const std::wstring wpath = filePath.wstring();
			m_handle = ::CreateFileW(
				wpath.c_str(),
				GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr,
				OPEN_EXISTING,
				FILE_FLAG_NO_BUFFERING,
				nullptr);
			if (m_handle == INVALID_HANDLE_VALUE)
				return false;
			LARGE_INTEGER sz{};
			if (!::GetFileSizeEx(m_handle, &sz) || sz.QuadPart < static_cast<LONGLONG>(kDriveKeepAwakeBlockBytes))
			{
				Close();
				return false;
			}
			m_size = static_cast<uint64_t>(sz.QuadPart);
			m_buffer = ::VirtualAlloc(nullptr, kDriveKeepAwakeBlockBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			if (!m_buffer)
			{
				Close();
				return false;
			}
			return true;
#elif defined(__linux__) || defined(__APPLE__)
			const std::string spath = filePath.string();
#if defined(__linux__)
			m_fd = ::open(spath.c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC);
#else
			m_fd = ::open(spath.c_str(), O_RDONLY | O_CLOEXEC);
			if (m_fd >= 0 && ::fcntl(m_fd, F_NOCACHE, 1) == -1)
			{
				Close();
				return false;
			}
#endif
			if (m_fd < 0)
				return false;
			struct stat st{};
			if (::fstat(m_fd, &st) != 0 || !S_ISREG(st.st_mode) ||
			    static_cast<uint64_t>(st.st_size) < kDriveKeepAwakeBlockBytes)
			{
				Close();
				return false;
			}
			m_size = static_cast<uint64_t>(st.st_size);
			if (::posix_memalign(&m_buffer, kDriveKeepAwakeBlockBytes, kDriveKeepAwakeBlockBytes) != 0)
			{
				m_buffer = nullptr;
				Close();
				return false;
			}
			return true;
#else
			(void)filePath;
			return false;
#endif
		}

		bool ReadBlock(uint64_t blockIdx) noexcept
		{
			const uint64_t blocks = BlockCount();
			if (blocks == 0ull || !m_buffer)
				return false;
			const uint64_t offset = (blockIdx % blocks) * kDriveKeepAwakeBlockBytes;
#if defined(_WIN32)
			if (m_handle == INVALID_HANDLE_VALUE)
				return false;
			OVERLAPPED ov{};
			ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFull);
			ov.OffsetHigh = static_cast<DWORD>((offset >> 32u) & 0xFFFFFFFFull);
			DWORD bytesRead = 0;
			return ::ReadFile(m_handle, m_buffer, kDriveKeepAwakeBlockBytes, &bytesRead, &ov) != 0 && bytesRead > 0;
#elif defined(__linux__) || defined(__APPLE__)
			if (m_fd < 0)
				return false;
			return ::pread(m_fd, m_buffer, kDriveKeepAwakeBlockBytes, static_cast<off_t>(offset)) > 0;
#else
			(void)offset;
			return false;
#endif
		}

		uint64_t BlockCount() const noexcept
		{
			return m_size / kDriveKeepAwakeBlockBytes;
		}

	private:
#if defined(_WIN32)
		HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
		int m_fd = -1;
#endif
		void* m_buffer = nullptr;
		uint64_t m_size = 0ull;
	};

	class DriveKeepAwake
	{
	public:
		using LogFn = std::function<void(const std::string&)>;

		DriveKeepAwake() = default;
		~DriveKeepAwake() { Stop(); }

		DriveKeepAwake(const DriveKeepAwake&) = delete;
		DriveKeepAwake& operator=(const DriveKeepAwake&) = delete;

		bool Start(const std::filesystem::path& gameOrFilePath,
		           uint32_t intervalMs = kDriveKeepAwakeDefaultIntervalMs,
		           LogFn logFn = nullptr)
		{
			Stop();
			const std::filesystem::path filePath = ResolveKeepAwakeFilePath(gameOrFilePath);
			if (filePath.empty())
				return false;

			auto st = std::make_shared<State>();
			st->intervalMs = std::max<uint32_t>(intervalMs, 10u);
			{
				std::lock_guard lk(m_mtx);
				m_state = st;
			}
			// Detached worker so a sleeping drive that stalls ReadFile never blocks match teardown.
			std::thread([st, filePath, logFn = std::move(logFn)]() {
				UncachedBlockReader reader;
				if (!reader.Open(filePath) || reader.BlockCount() == 0ull)
				{
					st->exited.store(true, std::memory_order_release);
					return;
				}
				std::mt19937_64 rng(std::random_device{}());
				std::unique_lock lk(st->mtx);
				while (!st->cv.wait_for(lk, std::chrono::milliseconds(st->intervalMs),
				                        [&]() { return st->stop; }))
				{
					lk.unlock();
					const auto t0 = std::chrono::steady_clock::now();
					const bool ok = reader.ReadBlock(rng() % reader.BlockCount());
					const uint64_t tookUs = static_cast<uint64_t>(
						std::chrono::duration_cast<std::chrono::microseconds>(
							std::chrono::steady_clock::now() - t0).count());
					lk.lock();
					if (st->stop)
						break;
					const uint64_t count = st->readsCompleted.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
					if (!ok)
					{
						if (logFn)
							logFn("[DriveKeepAwake] Stopped: uncached read failed after " + std::to_string(count) + " read(s)");
						break;
					}
					if (tookUs >= kDriveKeepAwakeSlowReadUs && logFn)
					{
						logFn("[DriveKeepAwake] Slow uncached read took " +
							std::to_string(tookUs / 1000ull) + " ms (read #" + std::to_string(count) + ")");
					}
				}
				st->exited.store(true, std::memory_order_release);
			}).detach();
			return true;
		}

		void Stop() noexcept
		{
			std::shared_ptr<State> st;
			{
				std::lock_guard lk(m_mtx);
				st = std::move(m_state);
			}
			if (!st)
				return;
			{
				std::lock_guard slk(st->mtx);
				st->stop = true;
			}
			st->cv.notify_all();
		}

		bool IsActive() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_state && !m_state->exited.load(std::memory_order_acquire);
		}

		uint64_t ReadsCompleted() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_state ? m_state->readsCompleted.load(std::memory_order_acquire) : 0ull;
		}

	private:
		struct State
		{
			std::mutex mtx;
			std::condition_variable cv;
			bool stop = false;
			uint32_t intervalMs = kDriveKeepAwakeDefaultIntervalMs;
			std::atomic<bool> exited{ false };
			std::atomic<uint64_t> readsCompleted{ 0ull };
		};

		mutable std::mutex m_mtx;
		std::shared_ptr<State> m_state;
	};

	// =========================================================================
	// 2. Bounded Hot-Path Error Log Rate Limiter
	// =========================================================================
	// Allows an initial burst of N occurrences immediately, then suppresses
	// duplicates until the cooldown window elapses and reports the exact
	// suppressed count on the next allowed emission. Fixed-size key table
	// guarantees O(1) memory with zero heap allocations.

	class LogRateLimiter
	{
	public:
		explicit constexpr LogRateLimiter(uint32_t burstLimit = 5u, uint64_t windowMs = 2000ull) noexcept
			: m_burstLimit(burstLimit > 0u ? burstLimit : 1u)
			, m_windowMs(windowMs > 0ull ? windowMs : 1ull)
		{
		}

		void Reset() noexcept
		{
			m_initialized = false;
			m_windowStartMs = 0ull;
			m_windowCount = 0u;
			m_suppressed = 0ull;
		}

		bool Allow(uint64_t nowMs, uint64_t& suppressedOut) noexcept
		{
			suppressedOut = 0ull;
			if (!m_initialized || nowMs < m_windowStartMs || (nowMs - m_windowStartMs) >= m_windowMs)
			{
				suppressedOut = m_suppressed;
				m_initialized = true;
				m_windowStartMs = nowMs;
				m_windowCount = 1u;
				m_suppressed = 0ull;
				return true;
			}
			if (m_windowCount < m_burstLimit)
			{
				++m_windowCount;
				return true;
			}
			++m_suppressed;
			return false;
		}

		uint64_t PendingSuppressed() const noexcept { return m_suppressed; }

	private:
		uint32_t m_burstLimit = 5u;
		uint64_t m_windowMs = 2000ull;
		bool m_initialized = false;
		uint64_t m_windowStartMs = 0ull;
		uint32_t m_windowCount = 0u;
		uint64_t m_suppressed = 0ull;
	};

	template <size_t Capacity = 32u>
	class KeyedLogRateLimiter
	{
	public:
		explicit KeyedLogRateLimiter(uint32_t burstLimit = 5u, uint64_t windowMs = 2000ull) noexcept
			: m_burstLimit(burstLimit > 0u ? burstLimit : 1u)
			, m_windowMs(windowMs > 0ull ? windowMs : 1ull)
		{
		}

		static constexpr uint64_t HashText(std::string_view s) noexcept
		{
			uint64_t h = 14695981039346656037ull;
			for (char c : s)
			{
				h ^= static_cast<uint8_t>(c);
				h *= 1099511628211ull;
			}
			return h ^ (static_cast<uint64_t>(s.size()) << 32u);
		}

		void Reset() noexcept
		{
			std::lock_guard lk(m_mtx);
			for (auto& slot : m_slots)
				slot = Entry{};
		}

		bool Allow(uint64_t key, uint64_t nowMs, uint64_t& suppressedOut) noexcept
		{
			suppressedOut = 0ull;
			std::lock_guard lk(m_mtx);
			size_t matchIdx = Capacity;
			size_t emptyIdx = Capacity;
			size_t oldestIdx = 0u;
			uint64_t oldestTs = UINT64_MAX;
			for (size_t i = 0u; i < Capacity; ++i)
			{
				if (m_slots[i].used && m_slots[i].key == key)
				{
					matchIdx = i;
					break;
				}
				if (!m_slots[i].used && emptyIdx == Capacity)
					emptyIdx = i;
				if (m_slots[i].used && m_slots[i].lastSeenMs < oldestTs)
				{
					oldestTs = m_slots[i].lastSeenMs;
					oldestIdx = i;
				}
			}
			const size_t idx = (matchIdx != Capacity) ? matchIdx : ((emptyIdx != Capacity) ? emptyIdx : oldestIdx);
			if (matchIdx == Capacity)
			{
				m_slots[idx] = Entry{};
				m_slots[idx].used = true;
				m_slots[idx].key = key;
				m_slots[idx].limiter = LogRateLimiter(m_burstLimit, m_windowMs);
			}
			m_slots[idx].lastSeenMs = nowMs;
			return m_slots[idx].limiter.Allow(nowMs, suppressedOut);
		}

	private:
		struct Entry
		{
			bool used = false;
			uint64_t key = 0ull;
			uint64_t lastSeenMs = 0ull;
			LogRateLimiter limiter{};
		};

		uint32_t m_burstLimit = 5u;
		uint64_t m_windowMs = 2000ull;
		std::mutex m_mtx;
		std::array<Entry, Capacity> m_slots{};
	};

	// =========================================================================
	// 3. S4SK-Style Mutual-ACK Bounded-Linger Teardown Drain (S4PG & S4CP)
	// =========================================================================
	// Prevents a single dropped final UDP packet from stranding the remote peer
	// when closing pre-match sockets. Completes in ~1 RTT when both sides ACK,
	// or falls back cleanly at the bounded linger deadline for legacy peers.

	inline constexpr bool ShouldAdvertiseS4cpPeerLockAck(bool localLocked, uint8_t receivedPeerMask) noexcept
	{
		return localLocked && receivedPeerMask != 0u;
	}

	struct MutualAckTeardownState
	{
		static constexpr uint64_t kDefaultLingerMs = 250ull;
		static constexpr uint64_t kDefaultResendMs = 40ull;

		uint8_t localSlot = 0u;
		uint8_t expectedPeerMask = 0u;
		uint8_t receivedPeerMask = 0u;
		uint8_t peerAckedUsMask = 0u;
		bool armed = false;
		bool completed = false;
		uint64_t lingerDeadlineMs = 0ull;
		uint64_t nextSendMs = 0ull;

		void Reset(uint8_t localSlot_, uint8_t expectedPeerMask_) noexcept
		{
			localSlot = (localSlot_ < 8u) ? localSlot_ : 0u;
			expectedPeerMask = static_cast<uint8_t>(expectedPeerMask_ & ~(1u << localSlot));
			receivedPeerMask = 0u;
			peerAckedUsMask = 0u;
			armed = false;
			completed = false;
			lingerDeadlineMs = 0ull;
			nextSendMs = 0ull;
		}

		uint8_t LocalAckMask() const noexcept
		{
			return static_cast<uint8_t>((1u << localSlot) | receivedPeerMask);
		}

		void OnPeerTerminal(uint8_t peerSlot, uint8_t peerAckMask, bool acceptAckForLocal = true) noexcept
		{
			if (peerSlot >= 8u || peerSlot == localSlot)
				return;
			const uint8_t peerBit = static_cast<uint8_t>(1u << peerSlot);
			receivedPeerMask |= peerBit;
			if (acceptAckForLocal && (peerAckMask & static_cast<uint8_t>(1u << localSlot)) != 0u)
				peerAckedUsMask |= peerBit;
		}

		void OnPeerUnlocked(uint8_t peerSlot) noexcept
		{
			if (peerSlot >= 8u || peerSlot == localSlot)
				return;
			const uint8_t peerBit = static_cast<uint8_t>(1u << peerSlot);
			receivedPeerMask &= static_cast<uint8_t>(~peerBit);
			peerAckedUsMask &= static_cast<uint8_t>(~peerBit);
			armed = false;
			completed = false;
			lingerDeadlineMs = 0ull;
			nextSendMs = 0ull;
		}

		void OnLocalUnlocked() noexcept
		{
			peerAckedUsMask = 0u;
			armed = false;
			completed = false;
			lingerDeadlineMs = 0ull;
			nextSendMs = 0ull;
		}

		void OnLocalPayloadChanged() noexcept
		{
			OnLocalUnlocked();
		}

		void Arm(uint64_t nowMs, uint64_t lingerMs = kDefaultLingerMs) noexcept
		{
			if (armed)
				return;
			armed = true;
			completed = false;
			lingerDeadlineMs = nowMs + lingerMs;
			nextSendMs = nowMs;
		}

		bool AllPeersReceived() const noexcept
		{
			return (receivedPeerMask & expectedPeerMask) == expectedPeerMask;
		}

		bool AllPeersAckedUs() const noexcept
		{
			return expectedPeerMask == 0u || ((peerAckedUsMask & expectedPeerMask) == expectedPeerMask);
		}

		bool ShouldSend(uint64_t nowMs, uint64_t resendIntervalMs = kDefaultResendMs) noexcept
		{
			if (!armed || completed || nowMs < nextSendMs)
				return false;
			nextSendMs = nowMs + resendIntervalMs;
			return true;
		}

		bool ShouldComplete(uint64_t nowMs) noexcept
		{
			if (!armed)
				return false;
			if (completed)
				return true;
			if (AllPeersAckedUs() || nowMs >= lingerDeadlineMs)
			{
				completed = true;
				return true;
			}
			return false;
		}
	};

	// =========================================================================
	// 4. Opt-In S4MS / S4CP Mod-Agnostic Port-Color Sync Codec (R19)
	// =========================================================================
	// Backwards-compatible opt-in encoding inside existing 88-byte PreMatchPacket:
	//   - S4MS (isCharPickSync == 0):
	//       reserved[1] bit 7 (0x80) = hasPortColor
	//       stageVote                = cosmetic portColor (0..64, or 0xFF=unset)
	//     Legacy clients leave bit 7 == 0 (receiver decodes 0xFF) and ignore
	//     stageVote on receive (100% forward & backward compatible).
	//   - S4CP (isCharPickSync == 1):
	//       reserved[1] bit 2 (0x04) = hasPeerLockAck (stageVote carries ackSlotMask)
	//       reserved[1] bit 7 (0x80) = hasPortColor
	//       reserved[0] bits 2..7    = portColor + 1 (1..63 -> 0..62; 0 -> unset)

	inline constexpr uint8_t kS4msFlagHasPortColor = 0x80u;
	inline constexpr uint8_t kS4cpFlagPeerLockAck = 0x04u;
	inline constexpr uint8_t kS4cpFlagPeerDisconnect = 0x08u;
	inline constexpr uint8_t kS4cpFlagRematchSession = 0x10u;
	inline constexpr uint8_t kS4cpFlagHasDecidedStage = 0x20u;
	inline constexpr uint8_t kS4cpFlagDecidedStageOmega = 0x40u;
	inline constexpr uint8_t kS4cpFlagHasPortColor = 0x80u;
	inline constexpr uint8_t kS4msPortColorUnset = 0xFFu;
	inline constexpr uint8_t kS4msMaxPortColor = 64u;

	// Carries the decided stage + Omega form in S4CP while PeerLockAck is not yet active
	// (receivedPeerMask == 0u), so a peer stranded on StageSelectScene after a dropped S4SS burst
	// recovers immediately from the first incoming S4CP packet on the shared UDP/relay socket (#300).
	inline constexpr void PackS4cpDecidedStage(uint8_t decidedStageId,
	                                           uint8_t decidedStageForm,
	                                           uint8_t& stageVoteOut,
	                                           uint8_t& reserved1InOut) noexcept
	{
		if (decidedStageId != 0u && decidedStageId != 0xFFu &&
		    (reserved1InOut & kS4cpFlagPeerLockAck) == 0u)
		{
			stageVoteOut = decidedStageId;
			reserved1InOut |= kS4cpFlagHasDecidedStage;
			if (decidedStageForm != 0u)
				reserved1InOut |= kS4cpFlagDecidedStageOmega;
			else
				reserved1InOut &= static_cast<uint8_t>(~kS4cpFlagDecidedStageOmega);
		}
		else
		{
			reserved1InOut &= static_cast<uint8_t>(~(kS4cpFlagHasDecidedStage | kS4cpFlagDecidedStageOmega));
		}
	}

	inline constexpr bool UnpackS4cpDecidedStage(uint8_t stageVote,
	                                             uint8_t reserved1,
	                                             uint8_t& stageIdOut,
	                                             uint8_t& stageFormOut) noexcept
	{
		stageIdOut = 0xFFu;
		stageFormOut = 0u;
		if ((reserved1 & 0x02u) == 0u ||
		    (reserved1 & kS4cpFlagPeerDisconnect) != 0u ||
		    (reserved1 & kS4cpFlagPeerLockAck) != 0u ||
		    (reserved1 & kS4cpFlagHasDecidedStage) == 0u)
		{
			return false;
		}
		if (stageVote == 0u || stageVote == 0xFFu)
			return false;
		stageIdOut = stageVote;
		stageFormOut = ((reserved1 & kS4cpFlagDecidedStageOmega) != 0u) ? 1u : 0u;
		return true;
	}

	inline constexpr uint8_t SanitizePortColor(uint8_t rawCol, uint8_t maxCol = kS4msMaxPortColor) noexcept
	{
		const uint8_t cap = std::min<uint8_t>(maxCol, kS4msMaxPortColor);
		return (rawCol <= cap) ? rawCol : kS4msPortColorUnset;
	}

	inline constexpr void PackS4msPortColor(uint8_t portColor,
	                                        uint8_t fallbackStageVote,
	                                        uint8_t& stageVoteOut,
	                                        uint8_t& reserved1InOut) noexcept
	{
		const uint8_t clean = SanitizePortColor(portColor);
		if (clean != kS4msPortColorUnset)
		{
			stageVoteOut = clean;
			reserved1InOut |= kS4msFlagHasPortColor;
		}
		else
		{
			stageVoteOut = fallbackStageVote;
			reserved1InOut &= static_cast<uint8_t>(~kS4msFlagHasPortColor);
		}
	}

	inline constexpr uint8_t UnpackS4msPortColor(uint8_t stageVote,
	                                             uint8_t reserved1,
	                                             uint8_t maxCol = kS4msMaxPortColor) noexcept
	{
		if ((reserved1 & kS4msFlagHasPortColor) == 0u)
			return kS4msPortColorUnset;
		return SanitizePortColor(stageVote, maxCol);
	}

	inline constexpr uint8_t PackS4cpCtrlTypeAndPortColor(uint8_t ctrlType,
	                                                      uint8_t portColor,
	                                                      uint8_t& reserved1InOut) noexcept
	{
		uint8_t r0 = static_cast<uint8_t>(ctrlType & 0x03u);
		const uint8_t clean = SanitizePortColor(portColor, 62u);
		if (clean != kS4msPortColorUnset)
		{
			r0 |= static_cast<uint8_t>(((clean + 1u) & 0x3Fu) << 2u);
			reserved1InOut |= kS4cpFlagHasPortColor;
		}
		else
		{
			reserved1InOut &= static_cast<uint8_t>(~kS4cpFlagHasPortColor);
		}
		return r0;
	}

	inline constexpr uint8_t PackS4cpCtrlAndPortColor(bool isGc,
	                                                  uint8_t portColor,
	                                                  uint8_t& reserved1InOut) noexcept
	{
		return PackS4cpCtrlTypeAndPortColor(isGc ? 1u : 0u, portColor, reserved1InOut);
	}

	inline constexpr uint8_t UnpackS4cpPortColor(uint8_t reserved0,
	                                             uint8_t reserved1,
	                                             uint8_t maxCol = kS4msMaxPortColor) noexcept
	{
		if ((reserved1 & kS4cpFlagHasPortColor) == 0u)
			return kS4msPortColorUnset;
		const uint8_t encoded = static_cast<uint8_t>((reserved0 >> 2u) & 0x3Fu);
		if (encoded == 0u)
			return kS4msPortColorUnset;
		return SanitizePortColor(static_cast<uint8_t>(encoded - 1u), maxCol);
	}

	inline void ApplySyncedPortColorsToTable(uint8_t tableOut[8],
	                                         const std::array<uint8_t, 8>& slotColors,
	                                         int localSlot,
	                                         uint8_t localFallbackColor,
	                                         bool teamBattle,
	                                         uint8_t maxCol = kS4msMaxPortColor) noexcept
	{
		if (!tableOut)
			return;
		std::memset(tableOut, 0xFF, 8u);
		if (teamBattle)
			return;
		for (int s = 0; s < 8; ++s)
		{
			uint8_t col = slotColors[static_cast<size_t>(s)];
			if (s == localSlot && col == kS4msPortColorUnset)
				col = localFallbackColor;
			col = SanitizePortColor(col, maxCol);
			if (col != kS4msPortColorUnset)
				tableOut[s] = col;
		}
	}

	inline void SaveAndApplySyncedPortColorsToTable(uint8_t tableInOut[8],
	                                                std::array<uint8_t, 8>& savedOut,
	                                                const std::array<uint8_t, 8>& slotColors,
	                                                int localSlot,
	                                                uint8_t localFallbackColor,
	                                                bool teamBattle,
	                                                uint8_t maxCol = kS4msMaxPortColor) noexcept
	{
		if (!tableInOut)
			return;
		std::memcpy(savedOut.data(), tableInOut, 8u);
		ApplySyncedPortColorsToTable(tableInOut, slotColors, localSlot, localFallbackColor, teamBattle, maxCol);
	}

	inline void RestorePortColorTable(uint8_t tableOut[8], const std::array<uint8_t, 8>& saved) noexcept
	{
		if (!tableOut)
			return;
		std::memcpy(tableOut, saved.data(), 8u);
	}

	// Synchronizes a mod's 8-byte CSS chosen-color table (_pcrCol[0..7]) on each Online CSS frame:
	// - Once per CSS visit (at cssFrame >= 2), unconditionally clears all non-local slots to 0xFF
	//   and writes rememberedLocalColor into localSlotIdx regardless of any prior byte (preventing
	//   a Guest's slot 0 from inheriting the Host's color after Match 1).
	// - On every subsequent CSS frame after the 1-shot restore, polls table[localSlotIdx] immediately
	//   (no cssFrame >= 20 delay) so quick color changes or resets back to 0xFF are never missed.
	inline bool SyncCssPortColorFrame(uint8_t table[8],
	                                  int localSlotIdx,
	                                  uint32_t cssFrame,
	                                  bool& restoredThisVisit,
	                                  uint8_t& rememberedLocalColor,
	                                  uint8_t maxCol = kS4msMaxPortColor) noexcept
	{
		if (!table || localSlotIdx < 0 || localSlotIdx >= 8)
			return false;
		if (!restoredThisVisit && cssFrame >= 2u)
		{
			restoredThisVisit = true;
			const uint8_t remCol = SanitizePortColor(rememberedLocalColor, maxCol);
			for (int i = 0; i < 8; ++i)
			{
				if (i != localSlotIdx)
					table[i] = kS4msPortColorUnset;
			}
			table[localSlotIdx] = remCol;
			rememberedLocalColor = remCol;
			return true;
		}
		if (restoredThisVisit)
		{
			rememberedLocalColor = SanitizePortColor(table[localSlotIdx], maxCol);
		}
		return false;
	}

	// Snapshots live _pcrCol[localSlotIdx] at Ready / S4CP lock-in BEFORE BaseSnapshot restore.
	// When on CSS after the 1-shot visit restore, the live table byte is authoritative even when
	// reset back to 0xFF (default).
	inline uint8_t SnapshotCssPortColorAtLockIn(const uint8_t table[8],
	                                            int localSlotIdx,
	                                            bool onCssLive,
	                                            bool restoredThisVisit,
	                                            uint8_t& rememberedLocalColor,
	                                            uint8_t maxCol = kS4msMaxPortColor) noexcept
	{
		if (table && localSlotIdx >= 0 && localSlotIdx < 8 && onCssLive && restoredThisVisit)
		{
			const uint8_t live = SanitizePortColor(table[localSlotIdx], maxCol);
			rememberedLocalColor = live;
			return live;
		}
		return SanitizePortColor(rememberedLocalColor, maxCol);
	}

	// =========================================================================
	// 5. Poyo ExitKind Rate-Limiter Key + Per-Session Cap
	// =========================================================================
	// Keying on (kind << 32) | LR (rather than prevPc) prevents a wild jump
	// across heap memory from evicting the LRU table on every 4-byte word,
	// while SessionLogCapGate guarantees a hard upper bound on lines per session.

	inline constexpr uint64_t MakePoyoExitKindLogKey(uint32_t exitKind, uint32_t lr) noexcept
	{
		return (static_cast<uint64_t>(exitKind) << 32u) | static_cast<uint64_t>(lr);
	}

	enum class SessionCapDecision : uint8_t
	{
		Allow = 0,
		EmitFinalNotice = 1,
		Drop = 2,
	};

	class SessionLogCapGate
	{
	public:
		explicit constexpr SessionLogCapGate(uint64_t maxLines = 256ull) noexcept
			: m_maxLines(maxLines)
		{
		}

		SessionCapDecision Acquire() noexcept
		{
			const uint64_t prev = m_count.fetch_add(1ull, std::memory_order_relaxed);
			if (prev < m_maxLines)
				return SessionCapDecision::Allow;
			if (prev == m_maxLines)
				return SessionCapDecision::EmitFinalNotice;
			return SessionCapDecision::Drop;
		}

		void Reset() noexcept
		{
			m_count.store(0ull, std::memory_order_relaxed);
		}

	private:
		uint64_t m_maxLines = 256ull;
		std::atomic<uint64_t> m_count{ 0ull };
	};

	// =========================================================================
	// 6. Remembered CSS Nametag & KeyConfig Lifecycle + S4CP Payload Helpers
	// =========================================================================
	inline constexpr uint8_t kNoNameTagIdx = 120u;
	// Retail CharacterSelectNormalScene completes tryJoinAllPads / slot init by frame 22
	// (matching kRoomCssCursorReadyFrame). Re-restore remembered nametag if guest CSS init
	// resets appState+0xB58+1 to 120 during frames 2..21 so Bo3 Game 2/3, Paired Rematch,
	// and Room re-entry never wipe custom controls back to stock.
	inline constexpr uint32_t kCssNameTagSettleFrame = 22u;

	struct RememberedNameTagState
	{
		uint8_t idx = kNoNameTagIdx;
		bool hasKeyConfig = false;
		std::array<uint8_t, 60> keyConfig{};
		std::string nameTag;
		bool restoredThisCssVisit = false;
	};

	// Single-source-of-truth gate for polling or clearing live CSS nametag/KeyConfig
	// from guest RAM (appState + 0xB58 + slot*12 + 1).
	// Live CSS polling/clearing is ONLY permitted when on live CSS in an active
	// interactive CSS/search/char-pick state, outside PracticeScene waiting room,
	// after the 1-shot CSS visit restore has run, with zero pending launch or scene
	// transitions (e.g. BaseSnapshot -> LaunchMelee), and without test override.
	inline constexpr bool CanPollLiveCssNameTag(bool onCssLive,
	                                            bool isActiveCssState,
	                                            bool inPracticeQueue,
	                                            bool restoredThisCssVisit,
	                                            bool launchOrTransitionPending,
	                                            bool testOverride) noexcept
	{
		return onCssLive &&
		       isActiveCssState &&
		       !inPracticeQueue &&
		       restoredThisCssVisit &&
		       !launchOrTransitionPending &&
		       !testOverride;
	}

	// Single-source-of-truth commit gate for Smash4Css after SyncCssNameTagFrame:
	// - Once settled (restoredThisCssVisit == true), always commits (including explicit
	//   user clearing to "No Name" 120).
	// - During pre-settle frames (2..kCssNameTagSettleFrame-1), commits immediately on
	//   re-restores (restoredNow == true) or deliberate valid tag adoptions (< 120 matching
	//   syncedRemIdx), while refusing pre-settle "No Name" (120) clobbers.
	inline constexpr bool ShouldCommitCssNameTagSync(bool allowCommit,
	                                                 bool testOverride,
	                                                 bool restoredThisCssVisit,
	                                                 bool restoredNow,
	                                                 uint8_t liveTagIdx,
	                                                 uint8_t syncedRemIdx) noexcept
	{
		if (!allowCommit || testOverride)
			return false;
		return restoredThisCssVisit ||
		       restoredNow ||
		       (liveTagIdx < kNoNameTagIdx && syncedRemIdx == liveTagIdx);
	}

	// Synchronizes the local CSS slot nametag index (appState + 0xB58 + slot*12 + 1)
	// with remembered state on each CSS frame:
	// - Once per CSS visit (at cssFrame >= 2), if a nametag was remembered (idx < 120),
	//   verifies/re-finds it in SaveData and writes the resolved index into liveSlotTagIdxInOut
	//   BEFORE enabling live polling. Returns true when caller must write liveSlotTagIdxInOut
	//   and UTF-16BE LocalCssBlock[slot]+0x5C back into guest RAM.
	// - On steady-state frames after restore (restoredThisCssVisit == true), explicit user
	//   selection of "No Name" (idx >= 120) cleanly clears remembered state, and selecting
	//   any valid nametag (idx < 120) updates remembered idx/keyConfig/nameTag.
	// Room slot transitions reset g_restoredNameTagThisCssVisit on cssF >= 22; compute
	// settle frame relative to roomSlotTransitionFrame so Room re-entry gets a full settle
	// window instead of expiring immediately on the transition frame.
	inline constexpr uint32_t ComputeEffectiveCssNameTagSettleFrame(
		uint32_t baseSettleFrame, uint32_t roomSlotTransitionFrame) noexcept
	{
		const uint32_t effBase = (baseSettleFrame < 2u) ? 2u : baseSettleFrame;
		if (roomSlotTransitionFrame == 0u)
			return effBase;
		const uint64_t rel = static_cast<uint64_t>(roomSlotTransitionFrame) + static_cast<uint64_t>(effBase);
		return (rel > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(rel);
	}

	inline constexpr bool IsCssNameTagTransitionPendingFlags(
		bool pendingForceLaunch,
		bool awaitingEnterState3,
		bool awaitingPracticeLaunch,
		bool inOnlineStageStrike,
		bool hasPendingReplaceScene,
		bool pendingLaunch,
		bool pendingSaltyRunback,
		bool pendingReenterSss,
		bool pairedPendingCssEntry,
		bool postStrikeCharPickActive,
		bool postStrikePopSssToCss) noexcept
	{
		return pendingForceLaunch ||
		       awaitingEnterState3 ||
		       awaitingPracticeLaunch ||
		       inOnlineStageStrike ||
		       hasPendingReplaceScene ||
		       pendingLaunch ||
		       pendingSaltyRunback ||
		       pendingReenterSss ||
		       pairedPendingCssEntry ||
		       postStrikeCharPickActive ||
		       postStrikePopSssToCss;
	}

	// Parses GameCubeController uuid ("<adapter>_<port>", e.g. "0_0".."1_3") into global port 0..7.
	inline constexpr bool TryParseGameCubeControllerUuid(std::string_view uuid, uint32_t& outGlobalPort) noexcept
	{
		outGlobalPort = 0u;
		if (uuid.size() != 3u || uuid[1] != '_')
			return false;
		if (uuid[0] < '0' || uuid[0] > '1' || uuid[2] < '0' || uuid[2] > '3')
			return false;
		outGlobalPort = static_cast<uint32_t>(uuid[0] - '0') * 4u + static_cast<uint32_t>(uuid[2] - '0');
		return true;
	}

	struct DualBoundGcPadDecision
	{
		bool suppressInput = false;
		bool suppressSourceSwitch = false;
		bool suppressGcDeviceReads = false;
	};

	// Prevents an emulated KPAD/VPAD profile bound to <api>GameCube</api> on an active physical
	// WUP-028 port from double-firing into VPAD/KPAD + HPAD or racing g_activeLocalSource when
	// GameCubeAdapterMapControllers=false (fixes #292/#293 and hybrid-slot dual-fire bypass).
	inline constexpr DualBoundGcPadDecision EvaluateDualBoundGameCubeEmulatedPadPolicy(
		bool gcAdapterMapControllers,
		uint8_t connectedPhysicalGcPortMask,
		uint8_t activePhysicalGcInputMask,
		uint8_t emulatedPadGcBackedPortMask,
		bool emulatedPadHasNonGcController) noexcept
	{
		DualBoundGcPadDecision out{};
		if (gcAdapterMapControllers)
			return out;
		const uint8_t overlapConnected = static_cast<uint8_t>(emulatedPadGcBackedPortMask & connectedPhysicalGcPortMask);
		if (overlapConnected == 0u)
			return out;
		// Always suppress individual <api>GameCube</api> device reads at the controller/mapping
		// layer for overlapping WUP-028 ports, even in hybrid slots sharing a non-GC controller.
		out.suppressGcDeviceReads = true;
		if (!emulatedPadHasNonGcController)
		{
			out.suppressInput = true;
			out.suppressSourceSwitch = true;
			return out;
		}
		if ((emulatedPadGcBackedPortMask & activePhysicalGcInputMask) != 0u)
		{
			out.suppressInput = true;
			out.suppressSourceSwitch = true;
		}
		return out;
	}

	// Writes up to 10 UTF-8 characters (UTF-16BE + NUL, 22 bytes) into entry92[0x44..0x59],
	// which retail CSS::commitSlotEntry (0x0290ADA4) copies to LocalCssBlock[slot] + 0x5C.
	inline void WriteUtf16BeNameTagToEntry92(uint8_t* dst92, std::string_view tagUtf8) noexcept
	{
		if (!dst92)
			return;
		uint8_t* dst = dst92 + 0x44u;
		std::memset(dst, 0, 22u);
		size_t outIdx = 0u;
		size_t i = 0u;
		while (i < tagUtf8.size() && outIdx < 10u)
		{
			const uint8_t c0 = static_cast<uint8_t>(tagUtf8[i]);
			uint16_t cp = 0u;
			if (c0 < 0x80u)
			{
				cp = c0;
				i += 1u;
			}
			else if ((c0 & 0xE0u) == 0xC0u && i + 1u < tagUtf8.size())
			{
				cp = static_cast<uint16_t>(((c0 & 0x1Fu) << 6u) | (static_cast<uint8_t>(tagUtf8[i + 1u]) & 0x3Fu));
				i += 2u;
			}
			else if ((c0 & 0xF0u) == 0xE0u && i + 2u < tagUtf8.size())
			{
				cp = static_cast<uint16_t>(((c0 & 0x0Fu) << 12u) |
				                           ((static_cast<uint8_t>(tagUtf8[i + 1u]) & 0x3Fu) << 6u) |
				                           (static_cast<uint8_t>(tagUtf8[i + 2u]) & 0x3Fu));
				i += 3u;
			}
			else
			{
				i += 1u;
				continue;
			}
			dst[outIdx * 2u + 0u] = static_cast<uint8_t>((cp >> 8u) & 0xFFu);
			dst[outIdx * 2u + 1u] = static_cast<uint8_t>(cp & 0xFFu);
			++outIdx;
		}
		dst[outIdx * 2u + 0u] = 0u;
		dst[outIdx * 2u + 1u] = 0u;
	}

	// Zeroes the 22-byte UTF-16BE nametag at LocalCssBlock[other] + 0x5C so CSS::panelNametag_refresh
	// (0x028B7204 isTagUniqueAcrossSlots) never false-trips a duplicate-tag wipe to 120 ("No Name").
	inline void ClearNonLocalCssSlotNameTag22(uint8_t* slotBase) noexcept
	{
		if (!slotBase)
			return;
		std::memset(slotBase + 0x5Cu, 0, 22u);
	}

	// Distinguishes explicit user nametag menu selection (caller LR 0x028B7B2C) from
	// CSS::panelNametag_refresh init / duplicate-tag wipe (LR inside [0x028B7430, 0x028B7600)).
	inline constexpr bool IsExplicitUserCssNameTagCall(uint32_t callerLr) noexcept
	{
		return !(callerLr >= 0x028B7430u && callerLr < 0x028B7600u);
	}

	// Prevents an un-restored CSS transition lock-in from overwriting Game 1's valid KeyConfig
	// on g_activeSetup.players[mySlot] with hasKeyConfig = false.
	inline constexpr bool ShouldPreserveExistingSlotKeyConfigOnLockIn(
		bool lockedHasKc,
		bool existingHasKc,
		bool restoredThisCssVisit,
		bool transitionPending) noexcept
	{
		return !lockedHasKc && existingHasKc && (!restoredThisCssVisit || transitionPending);
	}

	// Resolves <userData>/game-assets-cache/stocks for WUP/VFS stock icon caching (#285):
	//   1. Explicit FORGLORY_GAME_ASSETS_CACHE_DIR -> <dir>/stocks
	//   2. FORGLORY_ONLINE_DIR (or SM4SHNET_ONLINE_DIR): if leaf == "online", <parent>/game-assets-cache/stocks,
	//      otherwise <dir>/game-assets-cache/stocks
	//   3. Cemu userDataPath: if leaf == "cemu-user", <parent>/game-assets-cache/stocks; else empty (standalone Cemu)
	inline std::filesystem::path ResolveGameAssetsStocksCacheDir(
		std::string_view explicitCacheDir,
		std::string_view onlineDir,
		std::string_view cemuUserDataDir)
	{
		auto asciiLowerEq = [](std::string_view a, std::string_view b) noexcept -> bool {
			if (a.size() != b.size())
				return false;
			for (size_t i = 0u; i < a.size(); ++i)
			{
				const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + ('a' - 'A')) : a[i];
				const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] + ('a' - 'A')) : b[i];
				if (ca != cb)
					return false;
			}
			return true;
		};
		auto stripTrailingSep = [](std::string_view sv) noexcept -> std::string_view {
			while (sv.size() > 1u && (sv.back() == '/' || sv.back() == '\\'))
				sv.remove_suffix(1u);
			return sv;
		};
		if (!explicitCacheDir.empty())
			return std::filesystem::path(stripTrailingSep(explicitCacheDir)) / "stocks";
		if (!onlineDir.empty())
		{
			const std::filesystem::path p(stripTrailingSep(onlineDir));
			const std::string leaf = p.filename().string();
			if (asciiLowerEq(leaf, "online") && p.has_parent_path())
				return p.parent_path() / "game-assets-cache" / "stocks";
			return p / "game-assets-cache" / "stocks";
		}
		if (!cemuUserDataDir.empty())
		{
			const std::filesystem::path p(stripTrailingSep(cemuUserDataDir));
			const std::string leaf = p.filename().string();
			if (asciiLowerEq(leaf, "cemu-user") && p.has_parent_path())
				return p.parent_path() / "game-assets-cache" / "stocks";
		}
		return {};
	}

	// Non-destructive preservation state for retail Smash 4's 8-slot persistent nametag table
	// at appState + 0xDBC (kVaAppSecondarySlotTagTable, 8 x be32, USA v304 0x03021308/0x03021370).
	// Guarantees:
	//  - Visiting Online (1v1 or Room Guest in slot 1..3) NEVER destroys Local Smash P2-P8 tags.
	//  - Tag changes made in Offline Local Smash / Training slot 0 flow into Online CSS.
	//  - Tag changes made in Online CSS (including Room Guest slot 1..3) flow back to slot 0
	//    on Online exit with retail uniqueness semantics (0x03021370) while keeping P2-P8 intact.
	struct OnlinePersistentTagOverlay
	{
		bool saved = false;
		std::array<uint8_t, 8> savedOfflineTags{
			kNoNameTagIdx, kNoNameTagIdx, kNoNameTagIdx, kNoNameTagIdx,
			kNoNameTagIdx, kNoNameTagIdx, kNoNameTagIdx, kNoNameTagIdx
		};
		uint8_t lastObservedOfflineSlot0Tag = kNoNameTagIdx;
		bool offlineSlot0ChangedSinceLastOnline = false;
		bool onlineTagExplicitlyUpdated = false;
		uint8_t latestOnlineTagIdx = kNoNameTagIdx;

		void Reset() noexcept
		{
			saved = false;
			savedOfflineTags.fill(kNoNameTagIdx);
			lastObservedOfflineSlot0Tag = kNoNameTagIdx;
			offlineSlot0ChangedSinceLastOnline = false;
			onlineTagExplicitlyUpdated = false;
			latestOnlineTagIdx = kNoNameTagIdx;
		}

		void OnOfflineSlotTagSelected(int panelSlot, uint8_t tagIdx) noexcept
		{
			const uint8_t clamped = (tagIdx < kNoNameTagIdx) ? tagIdx : kNoNameTagIdx;
			if (panelSlot == 0)
			{
				lastObservedOfflineSlot0Tag = clamped;
				offlineSlot0ChangedSinceLastOnline = true;
			}
			else if (clamped < kNoNameTagIdx && clamped == lastObservedOfflineSlot0Tag)
			{
				lastObservedOfflineSlot0Tag = kNoNameTagIdx;
			}
		}

		void OnOnlineLocalTagChanged(uint8_t tagIdx) noexcept
		{
			onlineTagExplicitlyUpdated = true;
			latestOnlineTagIdx = (tagIdx < kNoNameTagIdx) ? tagIdx : kNoNameTagIdx;
		}

		// Captures retail appState + 0xDBC[0..7] on Online entry and resolves the initial
		// online local tag index (returning true when rememberedIdxInOut was updated from offline).
		bool SnapshotOnOnlineEnter(const std::array<uint8_t, 8>& liveTable,
		                           uint8_t& rememberedIdxInOut,
		                           bool hasPendingBootTagName = false) noexcept
		{
			const uint8_t liveSlot0 = (liveTable[0] < kNoNameTagIdx) ? liveTable[0] : kNoNameTagIdx;
			if (!saved)
			{
				for (size_t i = 0u; i < 8u; ++i)
					savedOfflineTags[i] = (liveTable[i] < kNoNameTagIdx) ? liveTable[i] : kNoNameTagIdx;
				saved = true;
				onlineTagExplicitlyUpdated = false;
				latestOnlineTagIdx = kNoNameTagIdx;
			}
			if (offlineSlot0ChangedSinceLastOnline)
			{
				offlineSlot0ChangedSinceLastOnline = false;
				rememberedIdxInOut = liveSlot0;
				return true;
			}
			if (rememberedIdxInOut >= kNoNameTagIdx && !hasPendingBootTagName && liveSlot0 < kNoNameTagIdx)
			{
				rememberedIdxInOut = liveSlot0;
				return true;
			}
			return false;
		}

		// Computes the 8-slot appState + 0xDBC[0..7] table to restore on Online exit.
		// Preserves savedOfflineTags[1..7] untouched (except clearing a duplicate if slot 0 now
		// owns that exact tag index, matching retail SetPersistentNameTag 0x03021370).
		bool BuildOfflineRestoreTable(uint8_t finalOnlineTagIdx,
		                              bool hasFinalOnlineTag,
		                              std::array<uint8_t, 8>& outTable) noexcept
		{
			if (!saved)
				return false;
			outTable = savedOfflineTags;
			uint8_t slot0Tag = savedOfflineTags[0];
			if (onlineTagExplicitlyUpdated)
				slot0Tag = latestOnlineTagIdx;
			else if (hasFinalOnlineTag)
				slot0Tag = (finalOnlineTagIdx < kNoNameTagIdx) ? finalOnlineTagIdx : kNoNameTagIdx;

			outTable[0] = slot0Tag;
			if (slot0Tag < kNoNameTagIdx)
			{
				for (size_t s = 1u; s < 8u; ++s)
				{
					if (outTable[s] == slot0Tag)
						outTable[s] = kNoNameTagIdx;
				}
			}
			saved = false;
			onlineTagExplicitlyUpdated = false;
			latestOnlineTagIdx = kNoNameTagIdx;
			return true;
		}
	};

	// Verified USA v304 system_data.bin header words at sys_buf + 0x00 / +0x04.
	// Prevents boot tag resolution from prematurely wiping bootInitialTag while sys_buf
	// is still zero-filled before FSReadFile finishes loading system_data.bin.
	inline constexpr uint32_t kSystemDataHeaderSizeV304 = 0x00284030u;
	inline constexpr uint32_t kSystemDataFormatVersionV304 = 0x00010015u;
	inline constexpr uint32_t kSystemDataProfilesOffV304 = 0x027388u;
	inline constexpr uint8_t kUnchangedAppDbcSlot = 0xFFu;

	inline constexpr bool IsSaveDataSystemHeaderValid(uint32_t headerSizeBe32,
	                                                  uint32_t headerFormatBe32) noexcept
	{
		return headerSizeBe32 == kSystemDataHeaderSizeV304 &&
		       headerFormatBe32 == kSystemDataFormatVersionV304;
	}

	// Authoritative gate for seeding retail appState + 0xDBC[0] once on boot / Title return
	// so Offline Local Smash, Training Mode, and Online CSS all start with the player's tag:
	// - Waits until InitAppStateAll has initialized liveAppDbc[0] == kNoNameTagIdx (0x78).
	// - Never overrides an explicit user "No Name" clear on slot 0.
	// - Never steals a tag already held by Offline Local Smash P2-P8 (slots 1..7).
	inline constexpr bool ShouldSeedOfflineAppDbcSlot0(bool onlineCssSession,
	                                                   bool testOverride,
	                                                   bool userExplicitlyClearedOfflineSlot0,
	                                                   uint8_t resolvedIdx,
	                                                   const std::array<uint8_t, 8>& liveAppDbc) noexcept
	{
		if (onlineCssSession || testOverride || userExplicitlyClearedOfflineSlot0)
			return false;
		if (resolvedIdx >= kNoNameTagIdx)
			return false;
		if (liveAppDbc[0] != kNoNameTagIdx)
			return false;
		for (size_t s = 1u; s < 8u; ++s)
		{
			if (liveAppDbc[s] == resolvedIdx)
				return false;
		}
		return true;
	}

	enum class AccountTagReloadAction : uint8_t
	{
		KeepCurrent = 0,
		SeedNewBootTag = 1,
		ClearPreLoginBootSeed = 2,
	};

	// Governs async account UID transitions at boot (e.g. ""/"local" -> logged-in account UID):
	// - Never overrides a tag the user already explicitly selected/cleared on CSS this boot.
	// - Replaces a pre-login "local" boot seed with the logged-in account's effective tag,
	//   or clears the pre-login boot seed when the logged-in account selects None / "".
	inline constexpr AccountTagReloadAction EvaluateAccountTagReloadDecision(
		bool testOverride,
		bool userExplicitlyPickedTagThisBoot,
		bool currentTagIsBootSeeded,
		uint8_t currentRemIdx,
		bool currentRemNameEmpty,
		bool loadedFromDisk,
		bool loadedEffectiveTagNonEmpty) noexcept
	{
		if (testOverride || userExplicitlyPickedTagThisBoot)
			return AccountTagReloadAction::KeepCurrent;
		if (loadedFromDisk && loadedEffectiveTagNonEmpty)
		{
			if (currentTagIsBootSeeded || (currentRemIdx >= kNoNameTagIdx && currentRemNameEmpty))
				return AccountTagReloadAction::SeedNewBootTag;
			return AccountTagReloadAction::KeepCurrent;
		}
		if (currentTagIsBootSeeded)
			return AccountTagReloadAction::ClearPreLoginBootSeed;
		return AccountTagReloadAction::KeepCurrent;
	}

	// Re-resolves remembered active tag + 60-byte KeyConfig cleanly from live system_data.bin
	// RAM after in-game Options > Controls or Options > Names writes (matching BrawlOnline's
	// s.tagChosen = false refresh invariant):
	//  1. Controls edited in place -> refreshes 60-byte KeyConfig from live RAM.
	//  2. Earlier tag deleted (index shifted) -> re-finds exact tag name, updates idx + KeyConfig
	//     and syncs appState + 0xDBC[0] if it still pointed at oldIdx.
	//  3. Active tag renamed in place -> retail keeps appState + 0xDBC[0] == oldIdx while slot
	//     now carries the new non-empty tag; adopts renamed tag + fresh KeyConfig and flags
	//     shouldPersistRenamedTagOut = true so tag-selection.json updates too.
	//  4. Active tag deleted -> retail 0x0302141C cleared appState + 0xDBC[0] to 0x78 (or slot
	//     empty); cleanly falls back to "No Name" (120) without crash, garbage index, or
	//     adopting a stranger's shifted tag.
	template <typename LookupByIdxAndNameFn, typename LookupByIdxOnlyFn>
	inline bool ReconcileRememberedTagAfterSaveDataEdit(
		RememberedNameTagState& rem,
		uint8_t liveAppDbcSlot0,
		LookupByIdxAndNameFn&& lookupByIdxAndName,
		LookupByIdxOnlyFn&& lookupByIdxOnly,
		bool& shouldPersistRenamedTagOut,
		uint8_t& updatedAppDbcSlot0Out) noexcept
	{
		shouldPersistRenamedTagOut = false;
		updatedAppDbcSlot0Out = kUnchangedAppDbcSlot;
		if (rem.idx >= kNoNameTagIdx && rem.nameTag.empty())
			return false;

		const uint8_t oldIdx = rem.idx;
		uint8_t resolvedIdx = kNoNameTagIdx;
		std::array<uint8_t, 60> liveKc{};
		std::string liveTag;
		if (lookupByIdxAndName(oldIdx, rem.nameTag, resolvedIdx, liveKc, liveTag) &&
		    resolvedIdx < kNoNameTagIdx && !liveTag.empty())
		{
			const bool changed = (rem.idx != resolvedIdx) ||
			                     !rem.hasKeyConfig ||
			                     (rem.keyConfig != liveKc) ||
			                     (rem.nameTag != liveTag);
			rem.idx = resolvedIdx;
			rem.hasKeyConfig = true;
			rem.keyConfig = liveKc;
			rem.nameTag = std::move(liveTag);
			if (oldIdx < kNoNameTagIdx && resolvedIdx != oldIdx && liveAppDbcSlot0 == oldIdx)
				updatedAppDbcSlot0Out = resolvedIdx;
			return changed;
		}

		// Exact name not found: check whether retail kept appState + 0xDBC[0] == oldIdx
		// (in-place rename in Options > Names) vs cleared it to 0x78 (deletion via 0x0302141C).
		if (oldIdx < kNoNameTagIdx && liveAppDbcSlot0 == oldIdx)
		{
			uint8_t byIdxResolved = kNoNameTagIdx;
			std::array<uint8_t, 60> byIdxKc{};
			std::string byIdxTag;
			if (lookupByIdxOnly(oldIdx, byIdxResolved, byIdxKc, byIdxTag) &&
			    byIdxResolved == oldIdx && !byIdxTag.empty())
			{
				rem.idx = oldIdx;
				rem.hasKeyConfig = true;
				rem.keyConfig = byIdxKc;
				rem.nameTag = std::move(byIdxTag);
				shouldPersistRenamedTagOut = true;
				return true;
			}
		}

		// Deleted tag: cleanly fall back to "No Name" (120).
		rem.idx = kNoNameTagIdx;
		rem.hasKeyConfig = false;
		rem.keyConfig.fill(0);
		rem.nameTag.clear();
		if (liveAppDbcSlot0 == oldIdx && oldIdx < kNoNameTagIdx)
			updatedAppDbcSlot0Out = kNoNameTagIdx;
		return true;
	}

	// Replay and Spectate playback sessions are strictly read-only with respect to local
	// player persistence (tag-selection.json, last-tag.json, controls-dirty.signal, css-pick.json)
	// and must never mutate guest appState tag slots during playback boot.
	inline constexpr bool ShouldAllowLocalTagPersistenceMutation(
		bool isCliReplay,
		bool isReplayPlaybackActive,
		bool isSpectateEnabled,
		bool isSpectatePlaybackActive,
		bool isTestKeyConfigOverride) noexcept
	{
		return !isCliReplay && !isReplayPlaybackActive &&
		       !isSpectateEnabled && !isSpectatePlaybackActive &&
		       !isTestKeyConfigOverride;
	}

	template <typename LookupSaveDataFn>
	inline bool SyncCssNameTagFrame(uint8_t& liveSlotTagIdxInOut,
	                                uint32_t cssFrame,
	                                RememberedNameTagState& rem,
	                                bool testOverride,
	                                LookupSaveDataFn&& lookupSaveData,
	                                uint32_t settleFrame = 2u,
	                                bool allowPassiveNoNameClear = true) noexcept
	{
		const uint32_t effSettleFrame = (settleFrame < 2u) ? 2u : settleFrame;
		if (testOverride)
		{
			if (!rem.restoredThisCssVisit && cssFrame >= effSettleFrame)
				rem.restoredThisCssVisit = true;
			return false;
		}
		if (!rem.restoredThisCssVisit)
		{
			if (cssFrame < 2u)
				return false;
			if (cssFrame < effSettleFrame)
			{
				// Pre-settle window (frames 2..effSettleFrame-1): immediately adopt any valid
				// tag selection (< 120), or re-restore remembered tag if CSS init / tryJoinAllPads
				// wrote 120 ("No Name"), without flipping restoredThisCssVisit until settled.
				if (liveSlotTagIdxInOut < kNoNameTagIdx)
				{
					uint8_t resolvedIdx = kNoNameTagIdx;
					std::array<uint8_t, 60> kc{};
					std::string resolvedName;
					if (lookupSaveData(liveSlotTagIdxInOut, std::string{}, resolvedIdx, kc, resolvedName) &&
					    resolvedIdx == liveSlotTagIdxInOut)
					{
						rem.idx = liveSlotTagIdxInOut;
						rem.hasKeyConfig = true;
						rem.keyConfig = kc;
						rem.nameTag = std::move(resolvedName);
					}
					return false;
				}
				if (rem.idx < kNoNameTagIdx || !rem.nameTag.empty())
				{
					uint8_t resolvedIdx = kNoNameTagIdx;
					std::array<uint8_t, 60> kc{};
					std::string resolvedName;
					if (lookupSaveData(rem.idx, rem.nameTag, resolvedIdx, kc, resolvedName) && resolvedIdx < kNoNameTagIdx)
					{
						liveSlotTagIdxInOut = resolvedIdx;
						rem.idx = resolvedIdx;
						rem.hasKeyConfig = true;
						rem.keyConfig = kc;
						rem.nameTag = std::move(resolvedName);
						return true;
					}
				}
				return false;
			}
			if (rem.idx < kNoNameTagIdx || !rem.nameTag.empty())
			{
				uint8_t resolvedIdx = kNoNameTagIdx;
				std::array<uint8_t, 60> kc{};
				std::string resolvedName;
				if (lookupSaveData(rem.idx, rem.nameTag, resolvedIdx, kc, resolvedName) && resolvedIdx < kNoNameTagIdx)
				{
					liveSlotTagIdxInOut = resolvedIdx;
					rem.idx = resolvedIdx;
					rem.hasKeyConfig = true;
					rem.keyConfig = kc;
					rem.nameTag = std::move(resolvedName);
					rem.restoredThisCssVisit = true;
					return true;
				}
				rem.idx = kNoNameTagIdx;
				rem.hasKeyConfig = false;
				rem.keyConfig.fill(0);
				rem.nameTag.clear();
				rem.restoredThisCssVisit = true;
				return false;
			}
			rem.restoredThisCssVisit = true;
		}

		// Steady-state live poll after 1-shot visit restore.
		if (liveSlotTagIdxInOut >= kNoNameTagIdx)
		{
			if (!allowPassiveNoNameClear && rem.idx < kNoNameTagIdx)
			{
				// Retail CSS::setNameTagIdx (0x028B70A0) hook owns explicit user "No Name" clears.
				// Re-restore remembered tag if a guest init/panel refresh transiently wrote 120.
				uint8_t resolvedIdx = kNoNameTagIdx;
				std::array<uint8_t, 60> kc{};
				std::string resolvedName;
				if (lookupSaveData(rem.idx, rem.nameTag, resolvedIdx, kc, resolvedName) && resolvedIdx < kNoNameTagIdx)
				{
					liveSlotTagIdxInOut = resolvedIdx;
					rem.idx = resolvedIdx;
					rem.hasKeyConfig = true;
					rem.keyConfig = kc;
					rem.nameTag = std::move(resolvedName);
					return true;
				}
				return false;
			}
			rem.idx = kNoNameTagIdx;
			rem.hasKeyConfig = false;
			rem.keyConfig.fill(0);
			rem.nameTag.clear();
			return false;
		}
		uint8_t resolvedIdx = kNoNameTagIdx;
		std::array<uint8_t, 60> kc{};
		std::string resolvedName;
		if (lookupSaveData(liveSlotTagIdxInOut, std::string{}, resolvedIdx, kc, resolvedName) &&
		    resolvedIdx == liveSlotTagIdxInOut)
		{
			rem.idx = liveSlotTagIdxInOut;
			rem.hasKeyConfig = true;
			rem.keyConfig = kc;
			rem.nameTag = std::move(resolvedName);
		}
		return false;
	}

	// Snapshots local nametag and KeyConfig for match setup / S4CP / Waiting Room launch.
	// Only polls live guest CSS RAM when on live CSS, NOT in Waiting Room, and AFTER the
	// 1-shot CSS re-entry restore has run; otherwise uses preserved remembered state directly.
	// readLive(uint8_t& idxOut, std::array<uint8_t, 60>& kcOut, std::string& tagOut) returns
	// true when guest appState+0xB58 was readable (with idxOut == 120 meaning explicit No Name).
	template <typename ReadLiveFn>
	inline void SnapshotNameTagAndKeyConfigForMatch(bool onCssLive,
	                                                bool isActiveCssState,
	                                                bool inPracticeQueue,
	                                                bool launchOrTransitionPending,
	                                                bool testOverride,
	                                                const std::array<uint8_t, 60>& testKc,
	                                                RememberedNameTagState& rem,
	                                                bool& hasKcOut,
	                                                std::array<uint8_t, 60>& kcOut,
	                                                std::string& tagOut,
	                                                ReadLiveFn&& readLive,
	                                                bool allowPassiveNoNameClear = true) noexcept
	{
		if (testOverride)
		{
			hasKcOut = true;
			kcOut = testKc;
			tagOut.clear();
			return;
		}
		if (CanPollLiveCssNameTag(onCssLive, isActiveCssState, inPracticeQueue,
		                          rem.restoredThisCssVisit, launchOrTransitionPending, false))
		{
			uint8_t liveIdx = kNoNameTagIdx;
			std::array<uint8_t, 60> liveKc{};
			std::string liveTag;
			if (readLive(liveIdx, liveKc, liveTag))
			{
				if (liveIdx < kNoNameTagIdx)
				{
					rem.idx = liveIdx;
					rem.hasKeyConfig = true;
					rem.keyConfig = liveKc;
					rem.nameTag = std::move(liveTag);
				}
				else if (allowPassiveNoNameClear)
				{
					rem.idx = kNoNameTagIdx;
					rem.hasKeyConfig = false;
					rem.keyConfig.fill(0);
					rem.nameTag.clear();
				}
			}
		}
		hasKcOut = rem.hasKeyConfig;
		kcOut = rem.hasKeyConfig ? rem.keyConfig : std::array<uint8_t, 60>{};
		tagOut = rem.nameTag;
	}

	// Packs custom Smash 4 nametag and 60B KeyConfig into an S4CP PreMatchPacket without
	// ever clobbering pktTagOut with account displayName.
	inline void PackS4cpNameTagAndKeyConfig(bool hasKeyConfig,
	                                        const std::array<uint8_t, 60>& keyConfig,
	                                        std::string_view customNameTag,
	                                        uint8_t& pktHasKcOut,
	                                        uint8_t pktKcOut[60],
	                                        char pktTagOut[16]) noexcept
	{
		pktHasKcOut = hasKeyConfig ? 1u : 0u;
		if (pktKcOut)
		{
			if (hasKeyConfig)
				std::memcpy(pktKcOut, keyConfig.data(), 60u);
			else
				std::memset(pktKcOut, 0, 60u);
		}
		if (pktTagOut)
		{
			std::memset(pktTagOut, 0, 16u);
			const size_t n = std::min<size_t>(customNameTag.size(), 15u);
			if (n > 0u)
				std::memcpy(pktTagOut, customNameTag.data(), n);
		}
	}

	inline void UnpackS4cpNameTagAndKeyConfig(uint8_t pktHasKc,
	                                          const uint8_t pktKc[60],
	                                          const char pktTag[16],
	                                          bool& peerHasKcOut,
	                                          std::array<uint8_t, 60>& peerKcOut,
	                                          std::string& peerTagOut) noexcept
	{
		peerHasKcOut = (pktHasKc != 0u);
		if (peerHasKcOut && pktKc)
			std::memcpy(peerKcOut.data(), pktKc, 60u);
		else
			peerKcOut.fill(0);
		peerTagOut.clear();
		if (pktTag)
		{
			size_t len = 0u;
			while (len < 15u && pktTag[len] != '\0')
				++len;
			peerTagOut.assign(pktTag, len);
		}
	}

	// =========================================================================
	// 5. Untrusted JSON Nesting-Depth & Float-to-Int Overflow Guards
	// =========================================================================
	// picojson parses arrays/objects recursively; a 4 KiB "[[[[..." payload overflows
	// the Windows 1 MiB stack (0xC0000005). Bound size and structural nesting before
	// invoking picojson::parse on any disk, replay, IPC, or HTTP JSON payload.

	inline constexpr size_t kDefaultMaxJsonNestingDepth = 64u;
	inline constexpr size_t kDefaultMaxJsonBytes = 1024u * 1024u;

	inline bool ValidateJsonNestingDepth(std::string_view json,
	                                     size_t maxDepth = kDefaultMaxJsonNestingDepth,
	                                     size_t maxBytes = kDefaultMaxJsonBytes) noexcept
	{
		if (json.empty() || json.size() > maxBytes)
			return false;
		size_t depth = 0u;
		bool inString = false;
		bool escaped = false;
		for (const char ch : json)
		{
			if (inString)
			{
				if (escaped)
				{
					escaped = false;
				}
				else if (ch == '\\')
				{
					escaped = true;
				}
				else if (ch == '"')
				{
					inString = false;
				}
				continue;
			}
			if (ch == '"')
			{
				inString = true;
				continue;
			}
			if (ch == '{' || ch == '[')
			{
				if (++depth > maxDepth)
					return false;
			}
			else if (ch == '}' || ch == ']')
			{
				if (depth == 0u)
					return false;
				--depth;
			}
		}
		return !inString && depth == 0u;
	}

	// Clamps any finite IEEE-754 double safely into int64_t range without UB.
	inline bool TryDoubleToInt64Clamped(double raw, int64_t& out) noexcept
	{
		if (!std::isfinite(raw))
			return false;
		constexpr double kMinI64 = -9223372036854775808.0;       // -2^63 (exact in IEEE-754 double)
		constexpr double kMaxI64Exact = 9223372036854774784.0;  // 2^63 - 1024 (largest double < 2^63)
		if (raw <= kMinI64)
		{
			out = std::numeric_limits<int64_t>::min();
			return true;
		}
		if (raw >= kMaxI64Exact)
		{
			out = std::numeric_limits<int64_t>::max();
			return true;
		}
		out = static_cast<int64_t>(raw);
		return true;
	}

	// Checks finiteness, int range, and integral value BEFORE casting double -> int (zero UB).
	inline bool TryDoubleToExactInt(double raw, int& out) noexcept
	{
		if (!std::isfinite(raw))
			return false;
		constexpr double kMinInt = static_cast<double>(std::numeric_limits<int>::min());
		constexpr double kMaxInt = static_cast<double>(std::numeric_limits<int>::max());
		if (raw < kMinInt || raw > kMaxInt)
			return false;
		if (std::trunc(raw) != raw)
			return false;
		out = static_cast<int>(raw);
		return true;
	}

	// =========================================================================
	// 6. Live SaveData Preservation Across BaseSnapshot Restore
	// =========================================================================
	// BaseSnapshot is captured once on first Online CSS entry and restores full
	// MEM2 on every match launch and Waiting Room exit. Without preserving
	// Smash 4's live SaveData buffer (system_data.bin + adjacent account_data.bin
	// + GuestMiiManager SaveData slots), any nametag/control profile, custom Mii,
	// option, or My Music edit made after BaseSnapshot capture is silently
	// rewound in guest RAM and permanently deleted on the next auto-save flush.
	//
	// Verified USA v304 cross_f.rpx landmarks (0x030CA15C..0x030CA58C):
	//   *(0x102F70C4) -> SaveManager -> +0x00 sys_buf (0x284030B system_data.bin)
	//   sys_buf + 0x027388..0x20EB88 = 120 x 0x4100 NameTag/KeyConfig profiles (*(0x1048EC94))
	//   sys_buf + 0x26FC20..0x27FCE8 = 99 x 0x298 Custom Mii Fighters
	//   sys_buf + 0x284038..0x28CA00 = 0x89C8B account_data.bin
	//   *(0x102F7350) -> GuestMiiManager -> inner -> +0x10 buf (slots 9..107, 96B each)

	inline constexpr uint32_t kSaveDataManagerPtrVa = 0x102F70C4u;
	inline constexpr uint32_t kGuestMiiManagerPtrVa = 0x102F7350u;
	inline constexpr uint32_t kSaveSystemDataSize = 0x00284030u;
	inline constexpr uint32_t kSaveAccountDataOff = 0x00284038u;
	inline constexpr uint32_t kSaveAccountDataSize = 0x000089C8u;
	inline constexpr uint32_t kSaveFormatVersion = 0x00010015u;
	inline constexpr uint32_t kSaveProfilesOff = 0x00027388u;
	inline constexpr uint32_t kSaveProfilesSize = 0x001E7800u;
	inline constexpr uint32_t kSaveMiiTableOff = 0x0026FC20u;
	inline constexpr uint32_t kSaveMiiTableSize = 99u * 0x298u;
	inline constexpr uint32_t kGuestMiiSaveSlotBase = 9u;
	inline constexpr uint32_t kGuestMiiSaveSlotMaxCount = 99u;
	inline constexpr uint32_t kGuestMiiFflSize = 96u;
	inline constexpr uint32_t kGuestMiiMaxSupportedSlots = 256u;

	inline uint32_t ReadBe32Bytes(const uint8_t* p) noexcept
	{
		return (static_cast<uint32_t>(p[0]) << 24u) |
		       (static_cast<uint32_t>(p[1]) << 16u) |
		       (static_cast<uint32_t>(p[2]) << 8u) |
		       static_cast<uint32_t>(p[3]);
	}

	inline bool HasValidSaveDataHeader(const uint8_t* buf, size_t len, uint32_t expectedSize) noexcept
	{
		if (!buf || len < 8u)
			return false;
		return ReadBe32Bytes(buf) == expectedSize &&
		       ReadBe32Bytes(buf + 4u) == kSaveFormatVersion;
	}

	struct LiveSaveDataPreservationSnapshot
	{
		uint32_t sysBufVa = 0u;
		std::vector<uint8_t> systemData;
		bool hasAccountData = false;
		std::vector<uint8_t> accountData;
		uint32_t guestMiiBufVa = 0u;
		uint32_t guestMiiSlotCount = 0u;
		std::vector<uint8_t> guestMiiSlots;

		bool IsValid() const noexcept
		{
			return sysBufVa >= 0x10000000u && systemData.size() == kSaveSystemDataSize;
		}
	};

	struct LiveSaveDataRestoreResult
	{
		bool restoredSystemData = false;
		bool restoredAccountData = false;
		bool restoredGuestMiiSlots = false;
		bool systemDataChanged = false;
		bool profilesChanged = false;
		bool miiTableChanged = false;
	};

	template <typename ReadBe32Fn, typename ReadBytesFn>
	inline bool CaptureLiveSaveDataBeforeBaseRestore(LiveSaveDataPreservationSnapshot& snapOut,
	                                                 ReadBe32Fn&& readBe32,
	                                                 ReadBytesFn&& readBytes) noexcept
	{
		snapOut = LiveSaveDataPreservationSnapshot{};
		uint32_t saveMgr = 0u;
		uint32_t sysBufVa = 0u;
		if (!readBe32(kSaveDataManagerPtrVa, saveMgr) || saveMgr < 0x10000000u)
			return false;
		if (!readBe32(saveMgr, sysBufVa) || sysBufVa < 0x10000000u)
			return false;

		uint8_t hdr[8]{};
		if (!readBytes(sysBufVa, hdr, sizeof(hdr)) ||
		    !HasValidSaveDataHeader(hdr, sizeof(hdr), kSaveSystemDataSize))
			return false;

		std::vector<uint8_t> sysCopy(kSaveSystemDataSize);
		if (!readBytes(sysBufVa, sysCopy.data(), sysCopy.size()))
			return false;

		snapOut.sysBufVa = sysBufVa;
		snapOut.systemData = std::move(sysCopy);

		const uint32_t accVa = sysBufVa + kSaveAccountDataOff;
		uint8_t accHdr[8]{};
		if (readBytes(accVa, accHdr, sizeof(accHdr)) &&
		    HasValidSaveDataHeader(accHdr, sizeof(accHdr), kSaveAccountDataSize))
		{
			std::vector<uint8_t> accCopy(kSaveAccountDataSize);
			if (readBytes(accVa, accCopy.data(), accCopy.size()))
			{
				snapOut.hasAccountData = true;
				snapOut.accountData = std::move(accCopy);
			}
		}

		uint32_t miiMgr = 0u;
		uint32_t inner = 0u;
		uint32_t maxSlots = 0u;
		uint32_t bufVa = 0u;
		if (readBe32(kGuestMiiManagerPtrVa, miiMgr) && miiMgr >= 0x10000000u &&
		    readBe32(miiMgr, inner) && inner >= 0x10000000u &&
		    readBe32(inner + 0x74u, maxSlots) &&
		    readBe32(inner + 0x10u, bufVa) &&
		    maxSlots >= 12u && maxSlots <= kGuestMiiMaxSupportedSlots &&
		    bufVa >= 0x10000000u)
		{
			const uint32_t slotCount = std::min<uint32_t>(
				kGuestMiiSaveSlotMaxCount, maxSlots - kGuestMiiSaveSlotBase);
			const uint32_t slotsVa = bufVa + kGuestMiiSaveSlotBase * kGuestMiiFflSize;
			const size_t totalBytes = static_cast<size_t>(slotCount) * kGuestMiiFflSize;
			std::vector<uint8_t> miiSlots(totalBytes);
			if (totalBytes > 0u && readBytes(slotsVa, miiSlots.data(), miiSlots.size()))
			{
				snapOut.guestMiiBufVa = bufVa;
				snapOut.guestMiiSlotCount = slotCount;
				snapOut.guestMiiSlots = std::move(miiSlots);
			}
		}

		return true;
	}

	template <typename ReadBe32Fn, typename ReadBytesFn, typename WriteBytesFn>
	inline LiveSaveDataRestoreResult RestoreLiveSaveDataAfterBaseRestore(
		const LiveSaveDataPreservationSnapshot& snap,
		ReadBe32Fn&& readBe32,
		ReadBytesFn&& readBytes,
		WriteBytesFn&& writeBytes) noexcept
	{
		LiveSaveDataRestoreResult res{};
		if (!snap.IsValid())
			return res;

		uint32_t postMgr = 0u;
		uint32_t postSysBufVa = 0u;
		if (!readBe32(kSaveDataManagerPtrVa, postMgr) || postMgr < 0x10000000u)
			return res;
		if (!readBe32(postMgr, postSysBufVa) || postSysBufVa != snap.sysBufVa)
			return res;

		std::vector<uint8_t> postSys(kSaveSystemDataSize);
		if (!readBytes(postSysBufVa, postSys.data(), postSys.size()) ||
		    !HasValidSaveDataHeader(postSys.data(), postSys.size(), kSaveSystemDataSize))
			return res;

		res.profilesChanged = (std::memcmp(
			postSys.data() + kSaveProfilesOff,
			snap.systemData.data() + kSaveProfilesOff,
			kSaveProfilesSize) != 0);
		res.miiTableChanged = (std::memcmp(
			postSys.data() + kSaveMiiTableOff,
			snap.systemData.data() + kSaveMiiTableOff,
			kSaveMiiTableSize) != 0);
		res.systemDataChanged = res.profilesChanged || res.miiTableChanged ||
		                        (std::memcmp(postSys.data(), snap.systemData.data(), kSaveSystemDataSize) != 0);

		if (res.systemDataChanged)
		{
			res.restoredSystemData = writeBytes(
				postSysBufVa, snap.systemData.data(), snap.systemData.size());
		}

		if (snap.hasAccountData && snap.accountData.size() == kSaveAccountDataSize)
		{
			const uint32_t accVa = postSysBufVa + kSaveAccountDataOff;
			std::vector<uint8_t> postAcc(kSaveAccountDataSize);
			if (readBytes(accVa, postAcc.data(), postAcc.size()) &&
			    HasValidSaveDataHeader(postAcc.data(), postAcc.size(), kSaveAccountDataSize) &&
			    std::memcmp(postAcc.data(), snap.accountData.data(), kSaveAccountDataSize) != 0)
			{
				res.restoredAccountData = writeBytes(
					accVa, snap.accountData.data(), snap.accountData.size());
			}
		}

		if (snap.guestMiiBufVa >= 0x10000000u && snap.guestMiiSlotCount > 0u &&
		    snap.guestMiiSlots.size() == static_cast<size_t>(snap.guestMiiSlotCount) * kGuestMiiFflSize)
		{
			uint32_t postMiiMgr = 0u;
			uint32_t postInner = 0u;
			uint32_t postMaxSlots = 0u;
			uint32_t postBufVa = 0u;
			if (readBe32(kGuestMiiManagerPtrVa, postMiiMgr) && postMiiMgr >= 0x10000000u &&
			    readBe32(postMiiMgr, postInner) && postInner >= 0x10000000u &&
			    readBe32(postInner + 0x74u, postMaxSlots) &&
			    readBe32(postInner + 0x10u, postBufVa) &&
			    postBufVa == snap.guestMiiBufVa &&
			    postMaxSlots >= kGuestMiiSaveSlotBase + snap.guestMiiSlotCount)
			{
				const uint32_t slotsVa = postBufVa + kGuestMiiSaveSlotBase * kGuestMiiFflSize;
				std::vector<uint8_t> postSlots(snap.guestMiiSlots.size());
				if (readBytes(slotsVa, postSlots.data(), postSlots.size()) &&
				    std::memcmp(postSlots.data(), snap.guestMiiSlots.data(), postSlots.size()) != 0)
				{
					res.restoredGuestMiiSlots = writeBytes(
						slotsVa, snap.guestMiiSlots.data(), snap.guestMiiSlots.size());
				}
			}
		}

		return res;
	}

	// =========================================================================
	// 7. Single Authoritative OnlineSessionBoundary & Zero-Bleed Scene Policy
	// =========================================================================
	// Verified USA v304 cross_f.rpx GlobalModeId (appState + 0x68, VA 0x104882A8):
	//   0x01 = Local 4P Smash, 0x0B (11) = Training Mode (0x02C88F4C -> SingleTrainingSeqCtrlScene),
	//   0x31 (49) = Special Smash, 0x32 (50) = 8-Player Smash.
	inline constexpr uint32_t kGlobalModeLocal4pSmash = 0x01u;
	inline constexpr uint32_t kGlobalModeTraining = 0x0Bu;
	inline constexpr uint32_t kGlobalModeSpecialSmash = 0x31u;
	inline constexpr uint32_t kGlobalMode8pSmash = 0x32u;

	inline constexpr bool IsOfflineLocalVsGlobalMode(uint32_t globalMode) noexcept
	{
		return globalMode == kGlobalModeLocal4pSmash ||
		       globalMode == kGlobalModeSpecialSmash ||
		       globalMode == kGlobalMode8pSmash;
	}

	// Verified USA v304 cross_f.rpx Training Mode scenes (SingleTrainingSeqCtrlScene ->
	// CharacterSelectTrainingScene -> StageSelectScene -> MeleeScene with globalMode == 11).
	inline constexpr bool IsTrainingModeScene(std::string_view sceneName) noexcept
	{
		return sceneName == "SingleTrainingSeqCtrlScene" ||
		       sceneName == "CharacterSelectTrainingScene";
	}

	inline constexpr bool ShouldUseVanillaFallbackLinkedStages(
		bool modOverlayActive,
		bool nonVanillaManifestActive) noexcept
	{
		return !modOverlayActive && !nonVanillaManifestActive;
	}

	// Cross-thread fail-closed disk-write protection for ModRulesetPlugin sys_buf [0x1074..0x1097]
	// overlay: stays active while online with an overlay OR whenever live sys_buf has not yet been
	// restored back to the pristine pre-online baseline (closes SetOnlineMode(false) -> FSA write race).
	inline constexpr bool ShouldProtectModRulesetDiskWrite(
		bool onlineMode,
		bool modOverlayActive,
		bool hasLiveSysBufOverlay) noexcept
	{
		return (onlineMode && modOverlayActive) || hasLiveSysBufOverlay;
	}

	inline constexpr bool ShouldRecordLocalSaveWriteSwitches(
		bool onlineMode,
		bool protectModRuleset,
		bool hasLiveSysBufOverlay) noexcept
	{
		return !onlineMode && !protectModRuleset && !hasLiveSysBufOverlay;
	}

	inline bool IsOfflineBoundaryScene(std::string_view sceneName, bool inOnlineRoom = false) noexcept
	{
		if (IsTrainingModeScene(sceneName) ||
		    sceneName == "MenuSequenceScene" ||
		    sceneName == "CharacterSelectMeleeScene" ||
		    sceneName == "CharacterSelectMelee8Scene" ||
		    sceneName == "CharacterSelect8PlayerScene" ||
		    sceneName == "CharacterSelectSpecialScene" ||
		    sceneName == "SingleSimpleSeqCtrlScene" ||
		    sceneName == "CharacterSelectSimpleScene" ||
		    sceneName == "CharacterSelectSimpleMultiScene" ||
		    sceneName == "SingleAllstarSeqCtrlScene" ||
		    sceneName == "CharacterSelectAllstarScene" ||
		    sceneName == "CharacterSelectAllstarMultiScene" ||
		    sceneName == "SingleEventSeqCtrlScene" ||
		    sceneName == "CharacterSelectEventScene" ||
		    sceneName == "CharacterSelectEventMultiScene" ||
		    sceneName == "WorldSmashSequenceScene" ||
		    sceneName == "WorldSmashViewSelectMiiScene" ||
		    sceneName == "WorldSmashViewSelectMapScene" ||
		    sceneName == "WorldSmashScene" ||
		    sceneName == "SingleKumiteSeqCtrlScene" ||
		    sceneName == "CharacterSelectKumiteScene" ||
		    sceneName == "CharacterSelectKumiteMultiScene" ||
		    sceneName == "BombSeqScene" ||
		    sceneName == "CharacterSelectBombScene" ||
		    sceneName == "CharacterSelectBombMultiScene" ||
		    sceneName == "HomerunSeqScene" ||
		    sceneName == "CharacterSelectHomerunContestScene" ||
		    sceneName == "CharacterSelectHomerunContestMultiVsScene" ||
		    sceneName == "CharacterSelectHomerunContestMultiCombiScene" ||
		    sceneName == "SingleOrderMasterSeqCtrlScene" ||
		    sceneName == "SingleOrderCrazySeqCtrlScene" ||
		    sceneName == "CharacterSelectOrderMasterScene" ||
		    sceneName == "CharacterSelectOrderCrazyScene" ||
		    sceneName == "ColSequenceScene" ||
		    sceneName == "ColFigShopSequenceScene" ||
		    sceneName == "ColRecordVsSequenceScene" ||
		    sceneName == "ColReplaySequenceScene" ||
		    sceneName == "RushSeqScene" ||
		    sceneName == "StageMakeSequenceScene" ||
		    sceneName == "CustomizeSequenceScene" ||
		    sceneName == "NfpSequenceScene" ||
		    sceneName == "CharaMakeSequenceScene" ||
		    sceneName == "OptionSequenceScene" ||
		    sceneName == "MenuCleargetterSequenceScene" ||
		    sceneName == "CommonClearGetterScene" ||
		    sceneName == "MeleeViewClearGetterScene" ||
		    sceneName == "TitleSequenceScene" ||
		    sceneName == "TitleViewTitleScene" ||
		    sceneName == "ModeMenuScene")
		{
			return true;
		}
		if (!inOnlineRoom &&
		    (sceneName == "RuleSequenceScene" ||
		     sceneName == "RuleViewRuleScene" ||
		     sceneName == "RuleViewStageSwitchScene" ||
		     sceneName == "RuleViewItemSwitchScene"))
		{
			return true;
		}
		return false;
	}

	inline bool IsOnlineOnlyScene(std::string_view sceneName) noexcept
	{
		return sceneName == "OnlineSequenceScene" ||
		       sceneName == "OnlineMeleeSequenceScene" ||
		       sceneName == "WifiViewTopScene" ||
		       sceneName == "MenuViewWifiScene" ||
		       sceneName == "MenuViewWifiOtherScene" ||
		       sceneName == "WifiViewFriendListScene" ||
		       sceneName == "MeleeViewAnyoneMatchingScene";
	}

	inline bool ShouldApplyMsbtOverrideInContext(bool onlineMode,
	                                             bool nativePopupOpen,
	                                             bool onlineMenuViewActive,
	                                             bool onlineStageStrikeActive,
	                                             std::string_view label) noexcept
	{
		if (label == "MmenPopup_button_1" || label == "MmenPopup_button_2")
			return onlineMode && nativePopupOpen;
		return onlineMode || nativePopupOpen || onlineMenuViewActive || onlineStageStrikeActive;
	}

	class OnlineSessionBoundary
	{
	public:
		using ModeChangeCallback = void (*)(bool active) noexcept;

		bool IsOnlineMode() const noexcept
		{
			return m_onlineMode.load(std::memory_order_acquire);
		}

		void SetOnlineMode(bool active) noexcept
		{
			const bool prev = m_onlineMode.exchange(active, std::memory_order_acq_rel);
			if (prev != active)
			{
				m_onlineModeEpoch.fetch_add(1u, std::memory_order_acq_rel);
				const ModeChangeCallback cb = m_modeChangeCb.load(std::memory_order_acquire);
				if (cb)
					cb(active);
			}
		}

		uint64_t GetOnlineModeEpoch() const noexcept
		{
			return m_onlineModeEpoch.load(std::memory_order_acquire);
		}

		void SetModeChangeCallback(ModeChangeCallback cb) noexcept
		{
			m_modeChangeCb.store(cb, std::memory_order_release);
		}

		// Returns true when `sceneName` is an offline boundary scene that cleared/kept online mode OFF.
		bool OnSceneEntered(std::string_view sceneName,
		                    bool inOnlineRoom,
		                    bool onlineCssSession,
		                    bool onlineMenuViewActive,
		                    bool bootToOnlinePending = false,
		                    bool menuSeqToCssPending = false) noexcept
		{
			if (sceneName.empty())
				return false;
			if (IsOnlineOnlyScene(sceneName))
			{
				SetOnlineMode(true);
				return false;
			}
			if (sceneName == "MenuSequenceScene")
			{
				if (!bootToOnlinePending && !menuSeqToCssPending && !onlineCssSession)
				{
					SetOnlineMode(false);
					return true;
				}
				return false;
			}
			if (IsOfflineBoundaryScene(sceneName, inOnlineRoom))
			{
				SetOnlineMode(false);
				return true;
			}
			if (sceneName == "MenuButtonSequenceScene" &&
			    !onlineCssSession && !onlineMenuViewActive &&
			    !bootToOnlinePending && !menuSeqToCssPending)
			{
				SetOnlineMode(false);
				return true;
			}
			if (sceneName == "MeleeLocalSequenceScene" && !onlineCssSession && !menuSeqToCssPending)
			{
				SetOnlineMode(false);
				return true;
			}
			return false;
		}

		void SetBootSdSuppressActive(bool active) noexcept
		{
			m_bootSdSuppress.store(active, std::memory_order_release);
		}

		bool ShouldSuppressEmptySdDuringBoot() const noexcept
		{
			return m_bootSdSuppress.load(std::memory_order_acquire);
		}

		uint64_t GetSnapshotRestoreEpoch() const noexcept
		{
			return m_snapshotRestoreEpoch.load(std::memory_order_acquire);
		}

		uint64_t BumpSnapshotRestoreEpoch() noexcept
		{
			return m_snapshotRestoreEpoch.fetch_add(1u, std::memory_order_acq_rel) + 1u;
		}

		void Reset() noexcept
		{
			SetOnlineMode(false);
			m_bootSdSuppress.store(false, std::memory_order_release);
			BumpSnapshotRestoreEpoch();
		}

	private:
		std::atomic<bool> m_onlineMode{ false };
		std::atomic<uint64_t> m_onlineModeEpoch{ 0u };
		std::atomic<bool> m_bootSdSuppress{ false };
		std::atomic<uint64_t> m_snapshotRestoreEpoch{ 0u };
		std::atomic<ModeChangeCallback> m_modeChangeCb{ nullptr };
	};

	inline OnlineSessionBoundary& GlobalOnlineSessionBoundary() noexcept
	{
		static OnlineSessionBoundary s_boundary;
		return s_boundary;
	}

	// =========================================================================
	// 8. Offline Random Stage Switch Snapshot (0xF4..0x114) & U1 +0x4BC Parity
	// =========================================================================
	inline constexpr uint32_t kAppStageSwitchRangeOff = 0xF4u;
	inline constexpr uint32_t kAppStageSwitchRangeSize = 0x21u; // 0xF4..0x114 inclusive (maskA 16B + maskB 16B + customStages 1B)
	inline constexpr uint32_t kCssColorPortPadSlotsOff = 0x4BCu; // 0x1048BDCC + 0x4BC = 0x1048C288 (4xM [PortColors_US_v288] table)

	struct SavedOfflineStageSwitchState
	{
		bool saved = false;
		std::array<uint8_t, kAppStageSwitchRangeSize> bytes{};
	};

	template <typename WriteU8Fn>
	inline void WriteAllCssPadSlotTables(uint32_t appStateVa,
	                                     uint32_t cssSelectionBlockVa,
	                                     uint32_t cssPadSlotsOff,
	                                     const std::array<uint8_t, 8>& padSlots,
	                                     WriteU8Fn&& writeU8) noexcept
	{
		for (uint32_t s = 0u; s < 8u; ++s)
		{
			writeU8(appStateVa + 0xB58u + s * 12u, padSlots[s]);
			writeU8(cssSelectionBlockVa + cssPadSlotsOff + s, padSlots[s]);
			writeU8(cssSelectionBlockVa + kCssColorPortPadSlotsOff + s, padSlots[s]);
		}
	}

	// =========================================================================
	// 9. 4xM Coexistence Kit (0x03269AD0, 14-VA Trigger Yield,
	//    Mii PracticeScene Slot, Room Rules +0x03 Handicap, FORGLORY_REPLAY_DIR)
	// =========================================================================
	inline constexpr bool IsPowerPcBranchTrampolineWord(uint32_t word) noexcept
	{
		// PowerPC opcode 18 (b / ba / bl / bla): top 6 bits == 0x48000000
		return (word & 0xFC000000u) == 0x48000000u;
	}

	inline constexpr std::array<uint32_t, 4> kLumenMcSetLabelVanillaPrologue = {
		0x7C0802A6u,
		0x9421FFE8u,
		0x93810008u,
		0x7C9C2378u,
	};

	inline constexpr bool IsValidLumenMcSetLabelEntry(const std::array<uint32_t, 4>& words) noexcept
	{
		const bool tailMatches =
			words[1] == kLumenMcSetLabelVanillaPrologue[1] &&
			words[2] == kLumenMcSetLabelVanillaPrologue[2] &&
			words[3] == kLumenMcSetLabelVanillaPrologue[3];
		if (!tailMatches)
			return false;
		return words[0] == kLumenMcSetLabelVanillaPrologue[0] || IsPowerPcBranchTrampolineWord(words[0]);
	}

	// Verified USA v304 cross_f.rpx trigger hook sites scanned for mod auto-yield
	// (4f88268 11-VA set: 4xM dev, Project 4, Sm4shGccTriggers_v304 PLUS 3 UCF_US_v288 exits).
	// `supportsStockEmulation` is strictly TRUE only for Sm4shGccTriggers_v304's unique hook
	// sites so user trigger-fix opt-out (StockEmulation) NEVER overrides independent gameplay
	// trigger mods like 4xM dev HardPressAirdodge_US_v288, Project 4, or UCF_US_v288 (#383).
	struct VanillaTriggerHookSite
	{
		uint32_t va = 0u;
		uint32_t vanillaWord = 0u;
		bool supportsStockEmulation = false;
	};

	inline constexpr std::array<VanillaTriggerHookSite, 14> kVanillaTriggerHookSites = {{
		{ 0x03458640u, 0x7C0802A6u, false }, // Project 4 PadGc::update entry (mflr r0)
		{ 0x03458680u, 0x2C030000u, false }, // 4xM dev _hpaClickHook (HardPressAirdodge_US_v288)
		{ 0x03458C30u, 0x7FE3FB78u, false }, // UCF_US_v288 PadGc::update exit #1 (mr r3, r31)
		{ 0x03458C34u, 0x915F0000u, true  }, // Sm4shGccTriggers_v304 PadGc::update store #1 (stw r10, 0(r31))
		{ 0x03458C7Cu, 0x7FE3FB78u, false }, // UCF_US_v288 PadGc::update exit #2 (mr r3, r31)
		{ 0x03458C8Cu, 0x915F0000u, true  }, // Sm4shGccTriggers_v304 PadGc::update store #2 (stw r10, 0(r31))
		{ 0x03458CDCu, 0x7FE3FB78u, false }, // UCF_US_v288 PadGc::update exit #3 (mr r3, r31)
		{ 0x03458CE0u, 0x915F0000u, true  }, // Sm4shGccTriggers_v304 PadGc::update store #3 (stw r10, 0(r31))
		{ 0x030B8F08u, 0x9421FFB8u, false }, // 4xM dev _hpaPadHook / Project 4 sub_030B8F08 entry
		{ 0x030B8F60u, 0x8183007Cu, false }, // Shared Sm4shGccTriggers_v304 / UCF_US_v288 mapper check
		{ 0x030B76E8u, 0x9421FFD0u, false }, // Project 4 sub_030B76E8 entry (stwu r1, -0x30(r1))
		{ 0x030B7724u, 0x811A0000u, true  }, // Sm4shGccTriggers_v304 sub_030B76E8 gc map enter (lwz r8, 0(r26))
		{ 0x030B7A5Cu, 0xBB210014u, true  }, // Sm4shGccTriggers_v304 sub_030B76E8 gc map exit (lmw r25, 20(r1))
		{ 0x02E71774u, 0x9421FF90u, false }, // 4xM dev _hpaCmdHook / Project 4 update_command
	}};

	struct GuestTriggerPatchScan
	{
		bool detected = false;
		bool supportsStockEmulation = false;
		uint32_t firstVa = 0u;
		uint32_t firstLiveWord = 0u;
		uint32_t firstVanillaWord = 0u;
	};

	template <typename ReadWordFn>
	inline GuestTriggerPatchScan DetectGuestTriggerPatchDetailWithReader(ReadWordFn&& tryReadU32) noexcept
	{
		GuestTriggerPatchScan scan{};
		for (const auto& site : kVanillaTriggerHookSites)
		{
			uint32_t liveWord = 0u;
			if (tryReadU32(site.va, liveWord) && liveWord != site.vanillaWord)
			{
				if (!scan.detected)
				{
					scan.detected = true;
					scan.firstVa = site.va;
					scan.firstLiveWord = liveWord;
					scan.firstVanillaWord = site.vanillaWord;
				}
				if (site.supportsStockEmulation)
					scan.supportsStockEmulation = true;
			}
		}
		return scan;
	}

	template <typename ReadWordFn>
	inline bool DetectGuestTriggerPatchWithReader(ReadWordFn&& tryReadU32,
	                                              uint32_t& outVa,
	                                              uint32_t& outLiveWord,
	                                              uint32_t& outVanillaWord) noexcept
	{
		const GuestTriggerPatchScan scan = DetectGuestTriggerPatchDetailWithReader(tryReadU32);
		if (!scan.detected)
			return false;
		outVa = scan.firstVa;
		outLiveWord = scan.firstLiveWord;
		outVanillaWord = scan.firstVanillaWord;
		return true;
	}

	enum class GcTriggerFixRuntimeMode : uint8_t
	{
		Off = 0,            // Vanilla hard-lock, or non-Vanilla mod without guest hooks and host fix disabled
		HostPrewireFix = 1, // Non-Vanilla mod without guest hooks, host pre-wire trigger fix active
		GuestAutoYield = 2, // Non-Vanilla mod with guest trigger hooks (e.g. Sm4shGccTriggers_v304), Auto/On -> host yields
		StockEmulation = 3, // Non-Vanilla mod with guest trigger hooks, user explicitly OFF -> local pre-wire stock emulation
	};

	struct ResolvedGcTriggerFixRuntimePolicy
	{
		GcTriggerFixRuntimeMode mode = GcTriggerFixRuntimeMode::Off;
		bool effectiveHostPrewireFix = false;
		bool guestTriggerAutoYield = false;
		uint8_t threshold = 48u;
	};

	inline constexpr const char* GcTriggerFixRuntimeModeName(GcTriggerFixRuntimeMode mode) noexcept
	{
		switch (mode)
		{
		case GcTriggerFixRuntimeMode::Off: return "off";
		case GcTriggerFixRuntimeMode::HostPrewireFix: return "host_prewire";
		case GcTriggerFixRuntimeMode::GuestAutoYield: return "guest_auto_yield";
		case GcTriggerFixRuntimeMode::StockEmulation: return "stock_emulation";
		}
		return "off";
	}

	inline bool ParseGcTriggerFixStockEmulationArg(std::string_view raw) noexcept
	{
		while (!raw.empty() && (raw.front() == '=' || raw.front() == ' ' || raw.front() == '\t'))
			raw.remove_prefix(1u);
		while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t'))
			raw.remove_suffix(1u);
		if (raw.empty())
			return false;
		std::string low;
		low.reserve(raw.size());
		for (unsigned char c : raw)
			low.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c));
		return low == "stock" || low == "stock_emulation" || low == "stock-emulation";
	}

	// Resolves runtime local GC trigger-fix behavior across all 3 operating modes:
	//  1. Vanilla Smash 4: HARD-LOCKED OFF regardless of CLI/env stock-emulation requests.
	//  2. Non-Vanilla mod with guest trigger hooks:
	//     - Bundled Sm4shGccTriggers_v304 (guestPatchSupportsStockEmulation=true, e.g. CDN 4xM af58749fc80a):
	//       * Auto/On (stockEmulationRequested=false): GuestAutoYield.
	//       * Off (stockEmulationRequested=true): StockEmulation (pre-wire tl>=48 => BTN_L on local GC pad).
	//     - Independent mod gameplay trigger patch (guestPatchSupportsStockEmulation=false, e.g. 4xM dev
	//       HardPressAirdodge_US_v288, Project 4, UCF_US_v288): ALWAYS GuestAutoYield, NEVER StockEmulation
	//       (synthesizing digital L/R clicks breaks light-press vs hardpress separation, #383).
	//  3. Non-Vanilla mod without guest trigger hooks (e.g. Stock 4xM 73e4aad4): honors baseHostFixEffective cleanly.
	inline constexpr ResolvedGcTriggerFixRuntimePolicy ResolveGcTriggerFixRuntimePolicy(
		bool isVanillaManifest,
		bool baseHostFixEffective,
		uint8_t threshold,
		bool guestTriggerPatchDetected,
		bool stockEmulationRequested,
		bool guestPatchSupportsStockEmulation = true) noexcept
	{
		ResolvedGcTriggerFixRuntimePolicy out{};
		out.threshold = threshold;
		if (isVanillaManifest)
		{
			out.mode = GcTriggerFixRuntimeMode::Off;
			out.effectiveHostPrewireFix = false;
			out.guestTriggerAutoYield = guestTriggerPatchDetected;
			return out;
		}
		if (guestTriggerPatchDetected)
		{
			if (stockEmulationRequested && guestPatchSupportsStockEmulation)
			{
				out.mode = GcTriggerFixRuntimeMode::StockEmulation;
				out.effectiveHostPrewireFix = true;
				out.guestTriggerAutoYield = false;
				return out;
			}
			out.mode = GcTriggerFixRuntimeMode::GuestAutoYield;
			out.effectiveHostPrewireFix = false;
			out.guestTriggerAutoYield = true;
			return out;
		}
		if (baseHostFixEffective)
		{
			out.mode = GcTriggerFixRuntimeMode::HostPrewireFix;
			out.effectiveHostPrewireFix = true;
			out.guestTriggerAutoYield = false;
			return out;
		}
		out.mode = GcTriggerFixRuntimeMode::Off;
		out.effectiveHostPrewireFix = false;
		out.guestTriggerAutoYield = false;
		return out;
	}

	inline constexpr uint32_t kMaxValidMiiSaveSlots = 99u;
	inline constexpr uint32_t kInvalidMiiSaveSlot = 0xFFFFFFFFu;

	inline constexpr uint32_t ResolveValidCssMiiSaveSlot(uint8_t fighterId,
	                                                     uint32_t liveCssMiiSlot,
	                                                     uint32_t rememberedMiiSlot) noexcept
	{
		if (fighterId < 1u || fighterId > 3u)
			return kInvalidMiiSaveSlot;
		if (liveCssMiiSlot < kMaxValidMiiSaveSlots)
			return liveCssMiiSlot;
		if (rememberedMiiSlot < kMaxValidMiiSaveSlots)
			return rememberedMiiSlot;
		// Default seeded SaveData Mii slot for class: 0=Brawler, 1=Swordfighter, 2=Gunner.
		return static_cast<uint32_t>(fighterId - 1u);
	}

	// Post-match / CSS rematch Mii save-slot resolver:
	//   - When userSelectedMiiThisVisit is true (explicit MiiSelectWindow commit during this CSS visit),
	//     liveCssMiiSlot is authoritative (even default class slot 0/1/2 or a new custom slot) and
	//     rememberedMiiSlot NEVER clobbers it.
	//   - When userSelectedMiiThisVisit is false and liveCssMiiSlot is ALREADY a valid custom
	//     (non-default) slot matching fighterId's class, preserve liveCssMiiSlot instead of reverting
	//     a deliberate Game 2+ custom Mii swap back to Game 1's slot.
	//   - When liveCssMiiSlot reverted to seeded default class slot (0/1/2) or invalid (>= 99) after
	//     Match 1 / BaseSnapshot restore, prefer valid rememberedMiiSlot of the same class.
	template <typename IsSlotClassValidFn>
	inline uint32_t ResolvePostMatchCssMiiSaveSlot(uint8_t fighterId,
	                                               uint32_t rememberedMiiSlot,
	                                               uint32_t liveCssMiiSlot,
	                                               IsSlotClassValidFn&& isSlotClassValid,
	                                               bool userSelectedMiiThisVisit = false) noexcept
	{
		if (fighterId < 1u || fighterId > 3u)
			return kInvalidMiiSaveSlot;
		const uint8_t expectedClass = static_cast<uint8_t>(fighterId - 1u);
		const uint32_t defaultClassSlot = static_cast<uint32_t>(expectedClass);
		const bool liveValid =
			(liveCssMiiSlot < kMaxValidMiiSaveSlots) && isSlotClassValid(liveCssMiiSlot, expectedClass);
		const bool remValid =
			(rememberedMiiSlot < kMaxValidMiiSaveSlots) && isSlotClassValid(rememberedMiiSlot, expectedClass);
		if (userSelectedMiiThisVisit)
		{
			if (liveValid)
				return liveCssMiiSlot;
			if (remValid)
				return rememberedMiiSlot;
			return defaultClassSlot;
		}
		if (liveValid && liveCssMiiSlot != defaultClassSlot)
			return liveCssMiiSlot;
		if (remValid)
			return rememberedMiiSlot;
		if (liveValid)
			return liveCssMiiSlot;
		return defaultClassSlot;
	}

	// Retail USA v304 cross_f.rpx (0x0290A66C..0x0290A750) LocalCssBlock[slot]+0x18 (entry92)
	// custom Mii Fighter fields extracted directly from SaveData system_data.bin (0x26FC20 + slot*0x298).
	struct CssMiiSelectionFields
	{
		uint32_t miiSaveSlot = kInvalidMiiSaveSlot;
		uint32_t playerSlotId = 0xFFu;
		uint8_t miiClass = 0u;
		std::array<uint8_t, 4> specials{ 0u, 0u, 0u, 0u };
		uint16_t outfitId = 0u;
		uint16_t hatId = 0u;
		uint8_t favColor = 0u;
		std::array<uint8_t, 22> nameUtf16Be{}; // 10 UTF-16BE chars + NUL (SaveData +0x6C -> entry92 +0x20)
		std::array<uint8_t, 96> fflStoreData{};
	};

	inline bool IsSystemDataMiiEntryMatchingClass(const uint8_t* sysBuf,
	                                              size_t sysLen,
	                                              uint32_t miiSlot,
	                                              uint8_t expectedClass) noexcept
	{
		constexpr size_t kTableOff = 0x26FC20u;
		constexpr size_t kEntryStride = 0x298u;
		if (!sysBuf || miiSlot >= kMaxValidMiiSaveSlots || expectedClass > 2u)
			return false;
		const size_t off = kTableOff + static_cast<size_t>(miiSlot) * kEntryStride;
		if (off + kEntryStride > sysLen)
			return false;
		const uint8_t* e = sysBuf + off;
		if ((e[0x0B0u] & 0x01u) == 0u)
			return false;
		const uint16_t rawClass = static_cast<uint16_t>(
			(static_cast<uint16_t>(e[0x082u]) << 8u) | static_cast<uint16_t>(e[0x083u]));
		return rawClass == static_cast<uint16_t>(expectedClass);
	}

	inline bool ExtractCssMiiSelectionFieldsFromSystemData(const uint8_t* sysBuf,
	                                                       size_t sysLen,
	                                                       uint8_t fighterId,
	                                                       uint32_t cssSlotIdx,
	                                                       uint32_t miiSlot,
	                                                       CssMiiSelectionFields& out) noexcept
	{
		out = CssMiiSelectionFields{};
		if (fighterId < 1u || fighterId > 3u)
			return false;
		const uint8_t expectedClass = static_cast<uint8_t>(fighterId - 1u);
		if (!IsSystemDataMiiEntryMatchingClass(sysBuf, sysLen, miiSlot, expectedClass))
			return false;

		constexpr size_t kTableOff = 0x26FC20u;
		constexpr size_t kEntryStride = 0x298u;
		const uint8_t* e = sysBuf + kTableOff + static_cast<size_t>(miiSlot) * kEntryStride;
		auto rdBe16 = [](const uint8_t* p) noexcept -> uint16_t {
			return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | static_cast<uint16_t>(p[1]));
		};

		out.miiSaveSlot = miiSlot;
		out.playerSlotId = (cssSlotIdx < 4u) ? cssSlotIdx : 0xFFu;
		out.miiClass = expectedClass;
		for (size_t i = 0u; i < 4u; ++i)
		{
			const uint16_t sp = rdBe16(e + 0x092u + i * 2u);
			out.specials[i] = (sp <= 2u) ? static_cast<uint8_t>(sp) : 0u;
		}
		// Retail USA v304 SaveData Mii entry: +0x84 = hat_id, +0x86 = outfit_id (0x02A4E888 / 0x02A4E8A0).
		out.hatId = std::min<uint16_t>(rdBe16(e + 0x084u), 97u);
		out.outfitId = std::min<uint16_t>(rdBe16(e + 0x086u), 124u);
		std::memcpy(out.fflStoreData.data(), e, out.fflStoreData.size());
		// FFLStoreData +0x18 (u16 LE): bits 10..13 = favColor (0..11), matching extract_ffl_fav_color.
		const uint16_t fflInfo = static_cast<uint16_t>(
			static_cast<uint16_t>(e[0x18u]) | (static_cast<uint16_t>(e[0x19u]) << 8u));
		const uint8_t rawCol = static_cast<uint8_t>((fflInfo >> 10u) & 0x0Fu);
		out.favColor = (rawCol <= 11u) ? rawCol : 0u;
		// Retail UTF-16BE custom Mii name at SaveData entry +0x6C (10 chars + NUL = 22 bytes).
		std::memcpy(out.nameUtf16Be.data(), e + 0x06Cu, out.nameUtf16Be.size());
		out.nameUtf16Be[20] = 0u;
		out.nameUtf16Be[21] = 0u;
		return true;
	}

	// Applies all retail 0x0290A66C custom Mii fields into a 92-byte CSS selection entry
	// (either PrepareSlotEntry92's dst[92] or LocalCssBlock[slot] + 0x18).
	inline void ApplyCssMiiSelectionFieldsToEntry92(uint8_t* entry92,
	                                                const CssMiiSelectionFields& fields) noexcept
	{
		if (!entry92)
			return;
		for (size_t i = 0u; i < 4u; ++i)
			entry92[0x0Cu + i] = (fields.specials[i] <= 2u) ? fields.specials[i] : 0u;
		// Retail 0x0290A6C4 / 0x0290A6CC: +0x1A = outfit_id (be16), +0x1C = hat_id (be16), +0x1E = fav_color (u8).
		entry92[0x1Au] = static_cast<uint8_t>((fields.outfitId >> 8u) & 0xFFu);
		entry92[0x1Bu] = static_cast<uint8_t>(fields.outfitId & 0xFFu);
		entry92[0x1Cu] = static_cast<uint8_t>((fields.hatId >> 8u) & 0xFFu);
		entry92[0x1Du] = static_cast<uint8_t>(fields.hatId & 0xFFu);
		entry92[0x1Eu] = fields.favColor;
		entry92[0x1Fu] = 0u;
		std::memset(entry92 + 0x20u, 0, 0x1Cu);
		std::memcpy(entry92 + 0x20u, fields.nameUtf16Be.data(), fields.nameUtf16Be.size());
		entry92[0x3Cu] = static_cast<uint8_t>((fields.playerSlotId >> 24u) & 0xFFu);
		entry92[0x3Du] = static_cast<uint8_t>((fields.playerSlotId >> 16u) & 0xFFu);
		entry92[0x3Eu] = static_cast<uint8_t>((fields.playerSlotId >> 8u) & 0xFFu);
		entry92[0x3Fu] = static_cast<uint8_t>(fields.playerSlotId & 0xFFu);
		entry92[0x40u] = static_cast<uint8_t>((fields.miiSaveSlot >> 24u) & 0xFFu);
		entry92[0x41u] = static_cast<uint8_t>((fields.miiSaveSlot >> 16u) & 0xFFu);
		entry92[0x42u] = static_cast<uint8_t>((fields.miiSaveSlot >> 8u) & 0xFFu);
		entry92[0x43u] = static_cast<uint8_t>(fields.miiSaveSlot & 0xFFu);
	}

	// Guards HookCssUpdate live Mii slot polling against transient CSS-init or post-match
	// default/invalid reads clobbering a valid remembered custom Mii slot before custom Mii
	// restoration has latched for this CSS visit, while always honoring an explicit user Mii
	// selection (userSelectedMiiThisVisit == true) or a live non-default custom slot.
	inline constexpr uint32_t ResolveObservedCssRememberedMiiSlot(uint8_t liveFid,
	                                                              uint32_t liveMiiSlot,
	                                                              uint8_t prevRememberedFid,
	                                                              uint32_t prevRememberedMiiSlot,
	                                                              uint32_t cssFrame,
	                                                              uint32_t settleFrame = kCssNameTagSettleFrame,
	                                                              bool customMiiRestoredThisVisit = true,
	                                                              bool userSelectedMiiThisVisit = false) noexcept
	{
		if (liveFid < 1u || liveFid > 3u)
			return kInvalidMiiSaveSlot;
		const uint32_t defaultClassSlot = static_cast<uint32_t>(liveFid - 1u);
		const bool hadCustomSameClass =
			(prevRememberedFid == liveFid) &&
			(prevRememberedMiiSlot < kMaxValidMiiSaveSlots) &&
			(prevRememberedMiiSlot != defaultClassSlot);
		if (liveMiiSlot >= kMaxValidMiiSaveSlots)
			return hadCustomSameClass ? prevRememberedMiiSlot : kInvalidMiiSaveSlot;
		if (userSelectedMiiThisVisit)
			return liveMiiSlot;
		if ((!customMiiRestoredThisVisit || cssFrame < settleFrame) &&
		    hadCustomSameClass && liveMiiSlot == defaultClassSlot)
			return prevRememberedMiiSlot;
		return liveMiiSlot;
	}

	inline constexpr bool ShouldRestoreCustomMiiOnCssFrame(uint8_t liveFid,
	                                                       uint32_t liveMiiSlot,
	                                                       uint32_t resolvedRememberedMiiSlot,
	                                                       uint32_t cssFrame,
	                                                       bool customMiiRestoredThisVisit,
	                                                       uint32_t settleFrame = kCssNameTagSettleFrame,
	                                                       bool userSelectedMiiThisVisit = false) noexcept
	{
		if (liveFid < 1u || liveFid > 3u || userSelectedMiiThisVisit)
			return false;
		if (resolvedRememberedMiiSlot >= kMaxValidMiiSaveSlots)
			return false;
		if (liveMiiSlot == resolvedRememberedMiiSlot)
			return false;
		return !customMiiRestoredThisVisit || (cssFrame < settleFrame);
	}

	inline void ResolveHandicapFromNativeRuleRow(uint8_t rawHandicapByte,
	                                             uint16_t prevMaxPct,
	                                             uint16_t fallbackRoomMaxPct,
	                                             bool& outHandicap,
	                                             uint16_t& outMaxPct,
	                                             uint8_t& outRuleByte) noexcept
	{
		if (rawHandicapByte != 0u)
		{
			outHandicap = true;
			const uint16_t cap = (prevMaxPct > 0u)
				? prevMaxPct
				: ((fallbackRoomMaxPct > 0u) ? fallbackRoomMaxPct : 300u);
			outMaxPct = std::min<uint16_t>(cap, 300u);
			outRuleByte = 2u;
		}
		else
		{
			outHandicap = false;
			outMaxPct = 0u;
			outRuleByte = 0u;
		}
	}

	// Resolves canonical Room time limit (minutes, 0..99) from Smash 4 native AppState rule bytes:
	// Stock mode (style == 1) stores its "More Rules -> Time Limit" at offset +0x0A, while Time (0)
	// and Coin (2) modes store their timer at offset +0x01 (#529).
	inline uint8_t ResolveTimeMinutesFromNativeRuleBytes(uint8_t style,
	                                                     uint8_t timeModeByte,
	                                                     uint8_t stockModeTimeLimitByte) noexcept
	{
		const uint8_t raw = ((style % 3u) == 1u) ? stockModeTimeLimitByte : timeModeByte;
		return std::min<uint8_t>(raw, 99u);
	}

	// Classifies whether an active Cemu GraphicPack normalized relative path belongs to a built-in
	// non-mod display/performance/visual pack (rather than a gameplay/content mod pack) (#527).
	inline bool IsBuiltInNonModGraphicPackPath(std::string_view normalizedRelPath)
	{
		std::string lower;
		lower.reserve(normalizedRelPath.size());
		for (unsigned char ch : normalizedRelPath)
		{
			if (ch == '\\')
				lower.push_back('/');
			else
				lower.push_back(static_cast<char>(std::tolower(ch)));
		}
		while (!lower.empty() && lower.front() == '/')
			lower.erase(lower.begin());

		constexpr std::string_view kBuiltInExactPaths[] = {
			"graphicpacks/4glorydisplay/rules.txt",
			"graphicpacks/4gloryresolutionscale/rules.txt",
			"graphicpacks/4glorylowspecvisuals/rules.txt",
			"graphicpacks/4glorycleanfdbackground/rules.txt",
			"graphicpacks/4glorynoboxingringscreen/rules.txt",
			"graphicpacks/4glorycontrasty/rules.txt",
		};
		for (std::string_view exact : kBuiltInExactPaths)
		{
			if (lower == exact)
				return true;
		}
		constexpr std::string_view kDownloadedPrefix = "graphicpacks/downloadedgraphicpacks/";
		if (lower.rfind(kDownloadedPrefix, 0u) == 0u)
		{
			// Community downloaded Mods/ packs are gameplay mods; visual/resolution/graphics/enhancements are not.
			if (lower.find("/mods/") == std::string::npos)
				return true;
		}
		return false;
	}

	struct ModGraphicPackActivationDiagnostic
	{
		bool expectedModActive = false;
		bool activationMismatch = false;
		uint32_t totalActivePacks = 0u;
		uint32_t activeModPacks = 0u;
		std::string expectedModKey;
		std::string expectedModLabel;
	};

	inline ModGraphicPackActivationDiagnostic EvaluateActiveModGraphicPackDiagnostic(
		const char* envModActive,
		const char* envModKey,
		const char* envModLabel,
		const std::vector<std::string>& activePackNormalizedPaths)
	{
		ModGraphicPackActivationDiagnostic out{};
		out.expectedModActive = (envModActive && envModActive[0] == '1' && envModActive[1] == '\0');
		if (envModKey && envModKey[0] != '\0')
			out.expectedModKey = envModKey;
		if (envModLabel && envModLabel[0] != '\0')
			out.expectedModLabel = envModLabel;
		out.totalActivePacks = static_cast<uint32_t>(activePackNormalizedPaths.size());
		for (const std::string& relPath : activePackNormalizedPaths)
		{
			if (!IsBuiltInNonModGraphicPackPath(relPath))
				++out.activeModPacks;
		}
		out.activationMismatch = out.expectedModActive && (out.activeModPacks == 0u);
		return out;
	}

	inline std::filesystem::path ResolveReplayDirectory(const std::filesystem::path& onlineDir,
	                                                    const std::filesystem::path& explicitReplayDir,
	                                                    const char* envReplayDir)
	{
		if (!explicitReplayDir.empty())
			return explicitReplayDir;
		if (envReplayDir && envReplayDir[0] != '\0')
		{
			std::string_view sv(envReplayDir);
			while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
				sv.remove_prefix(1u);
			while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
				sv.remove_suffix(1u);
			if (sv.size() >= 2u && ((sv.front() == '"' && sv.back() == '"') || (sv.front() == '\'' && sv.back() == '\'')))
			{
				sv.remove_prefix(1u);
				sv.remove_suffix(1u);
			}
			if (!sv.empty())
				return std::filesystem::path(sv);
		}
		if (!onlineDir.empty())
			return onlineDir / "replays";
		return {};
	}

	// =========================================================================
	// 10. Structured Machine-Readable online-events.jsonl Stream
	// =========================================================================
	inline std::string JsonEscapeString(std::string_view s)
	{
		std::string out;
		out.reserve(s.size() + 2u);
		out.push_back('"');
		for (unsigned char c : s)
		{
			switch (c)
			{
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\b': out += "\\b"; break;
			case '\f': out += "\\f"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if (c < 0x20u)
				{
					char buf[8]{};
					std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
					out += buf;
				}
				else
				{
					out.push_back(static_cast<char>(c));
				}
				break;
			}
		}
		out.push_back('"');
		return out;
	}

	class OnlineEventLogger
	{
	public:
		static bool IsExplicitDisableValue(std::string_view v) noexcept
		{
			while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front())))
				v.remove_prefix(1u);
			while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back())))
				v.remove_suffix(1u);
			if (v.empty())
				return false;
			if (v == "0")
				return true;
			std::string lower;
			lower.reserve(v.size());
			for (char c : v)
				lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
			return lower == "false" || lower == "off" || lower == "no";
		}

		static bool IsEnableTokenOnly(std::string_view v) noexcept
		{
			while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front())))
				v.remove_prefix(1u);
			while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back())))
				v.remove_suffix(1u);
			if (v == "1")
				return true;
			std::string lower;
			lower.reserve(v.size());
			for (char c : v)
				lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
			return lower == "true" || lower == "on" || lower == "yes";
		}

		static std::string FormatEventLine(uint64_t seq,
		                                   uint64_t tsMs,
		                                   uint64_t bootFrame,
		                                   std::string_view eventName,
		                                   std::string_view scene,
		                                   bool onlineMode,
		                                   std::string_view state,
		                                   std::string_view fieldsJson)
		{
			std::string line;
			line.reserve(160u + eventName.size() + scene.size() + state.size() + fieldsJson.size());
			line += "{\"seq\":";
			line += std::to_string(seq);
			line += ",\"ts_ms\":";
			line += std::to_string(tsMs);
			line += ",\"boot_frame\":";
			line += std::to_string(bootFrame);
			line += ",\"event\":";
			line += JsonEscapeString(eventName);
			line += ",\"scene\":";
			line += JsonEscapeString(scene);
			line += ",\"online_mode\":";
			line += (onlineMode ? "true" : "false");
			line += ",\"state\":";
			line += JsonEscapeString(state);
			line += ",\"fields\":";
			line += (!fieldsJson.empty() && fieldsJson.front() == '{' && fieldsJson.back() == '}')
				? fieldsJson
				: std::string_view("{}");
			line += "}\n";
			return line;
		}

		void Configure(const std::filesystem::path& onlineDir,
		               bool harnessPortSet,
		               const char* envEventsJsonl)
		{
			std::lock_guard lk(m_mtx);
			m_stream.close();
			m_outputPath.clear();
			m_enabled.store(false, std::memory_order_release);

			std::string_view envSv = envEventsJsonl ? std::string_view(envEventsJsonl) : std::string_view{};
			while (!envSv.empty() && std::isspace(static_cast<unsigned char>(envSv.front())))
				envSv.remove_prefix(1u);
			while (!envSv.empty() && std::isspace(static_cast<unsigned char>(envSv.back())))
				envSv.remove_suffix(1u);

			if (!envSv.empty() && IsExplicitDisableValue(envSv))
				return;

			std::filesystem::path targetPath;
			if (!envSv.empty())
			{
				if (IsEnableTokenOnly(envSv))
				{
					if (!onlineDir.empty())
						targetPath = onlineDir / "online-events.jsonl";
				}
				else
				{
					targetPath = std::filesystem::path(envSv);
				}
			}
			else if (harnessPortSet && !onlineDir.empty())
			{
				targetPath = onlineDir / "online-events.jsonl";
			}

			if (targetPath.empty())
				return;

			std::error_code ec;
			if (targetPath.has_parent_path())
				std::filesystem::create_directories(targetPath.parent_path(), ec);
			m_stream.open(targetPath, std::ios::out | std::ios::app | std::ios::binary);
			if (!m_stream.is_open())
				return;
			m_outputPath = std::move(targetPath);
			m_enabled.store(true, std::memory_order_release);
		}

		void Shutdown()
		{
			m_enabled.store(false, std::memory_order_release);
			std::lock_guard lk(m_mtx);
			if (m_stream.is_open())
			{
				m_stream.flush();
				m_stream.close();
			}
			m_outputPath.clear();
		}

		bool IsEnabled() const noexcept
		{
			return m_enabled.load(std::memory_order_acquire);
		}

		std::filesystem::path OutputPath() const
		{
			std::lock_guard lk(m_mtx);
			return m_outputPath;
		}

		void Emit(std::string_view eventName,
		          uint64_t bootFrame,
		          std::string_view scene,
		          bool onlineMode,
		          std::string_view state,
		          std::string_view fieldsJson = "{}") noexcept
		{
			if (!m_enabled.load(std::memory_order_acquire) || eventName.empty())
				return;
			try
			{
				const uint64_t seq = m_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
				const uint64_t tsMs = static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::system_clock::now().time_since_epoch()).count());
				const std::string line = FormatEventLine(
					seq, tsMs, bootFrame, eventName, scene, onlineMode, state, fieldsJson);
				std::lock_guard lk(m_mtx);
				if (!m_stream.is_open())
					return;
				m_stream.write(line.data(), static_cast<std::streamsize>(line.size()));
				m_stream.flush();
			}
			catch (...)
			{
			}
		}

	private:
		std::atomic<bool> m_enabled{ false };
		std::atomic<uint64_t> m_seq{ 0u };
		mutable std::mutex m_mtx;
		std::filesystem::path m_outputPath;
		std::ofstream m_stream;
	};

	inline OnlineEventLogger& GlobalOnlineEventLogger() noexcept
	{
		static OnlineEventLogger s_logger;
		return s_logger;
	}

	// =========================================================================
	// 11. RoomRoster -> Guest Team-Mode Synchronization
	// =========================================================================
	// Propagates the room host's authoritative Teams/FFA state from SM4M
	// RoomRoster (0x26) member team_id fields onto guest clients BEFORE
	// RoomSetTeamColor() or MatchFound so guests transmit valid team IDs
	// instead of kMatchNoTeam (0xFF) and render 2v2 Room CSS symmetrically.
	// teamsModeRawInOut matches BrawlOnlineCore::RoomTeamsMode (0=Ffa, 1=Teams).
	inline constexpr bool SyncGuestRoomTeamsFromRoster(
		bool isHost,
		bool hostPresentInRoster,
		bool hostHasTeamId,
		bool anyPeerHasTeamId,
		bool& roomTeamsInOut,
		uint8_t& teamsModeRawInOut,
		bool& teamColorsInOut) noexcept
	{
		if (isHost)
			return false;
		const bool wantTeams = hostPresentInRoster ? hostHasTeamId : anyPeerHasTeamId;
		bool changed = false;
		if (wantTeams)
		{
			if (!roomTeamsInOut)
			{
				roomTeamsInOut = true;
				changed = true;
			}
			if (teamsModeRawInOut == 0u)
			{
				teamsModeRawInOut = 1u;
				changed = true;
			}
			const bool wantColors = (teamsModeRawInOut == 1u || teamsModeRawInOut == 2u);
			if (teamColorsInOut != wantColors)
			{
				teamColorsInOut = wantColors;
				changed = true;
			}
		}
		else if (hostPresentInRoster)
		{
			if (roomTeamsInOut)
			{
				roomTeamsInOut = false;
				changed = true;
			}
			if (teamsModeRawInOut != 0u)
			{
				teamsModeRawInOut = 0u;
				changed = true;
			}
			if (teamColorsInOut)
			{
				teamColorsInOut = false;
				changed = true;
			}
		}
		return changed;
	}

	// =========================================================================
	// 12. Online Console Language Pin (In-Memory Only, Zero Disk Clobber)
	// =========================================================================
	// Pins Wii U console_language to English (1) in memory whenever 4Glory
	// online, replay, or live spectate mode is active so localized stage
	// archives (e.g. data(us_sp) / data(us_fr) on Animal Crossing stages) can
	// never diverge against EN peers, while keeping offline launches and
	// persisted settings.xml language preferences intact.
	inline constexpr bool IsExplicitlyFalseEnvValue(const char* raw) noexcept
	{
		if (!raw || raw[0] == '\0')
			return false;
		if (raw[0] == '0' && raw[1] == '\0')
			return true;
		if ((raw[0] == 'f' || raw[0] == 'F') &&
		    (raw[1] == 'a' || raw[1] == 'A') &&
		    (raw[2] == 'l' || raw[2] == 'L') &&
		    (raw[3] == 's' || raw[3] == 'S') &&
		    (raw[4] == 'e' || raw[4] == 'E') &&
		    raw[5] == '\0')
			return true;
		if ((raw[0] == 'o' || raw[0] == 'O') &&
		    (raw[1] == 'f' || raw[1] == 'F') &&
		    (raw[2] == 'f' || raw[2] == 'F') &&
		    raw[3] == '\0')
			return true;
		return false;
	}

	inline constexpr bool IsTruthyEnvValue(const char* raw) noexcept
	{
		return raw != nullptr && raw[0] != '\0' && !IsExplicitlyFalseEnvValue(raw);
	}

	inline constexpr bool IsTrainingModpackLaunchEnv(
		bool cliTrainingModpack,
		const char* envTrainingModpack) noexcept
	{
		return cliTrainingModpack || IsTruthyEnvValue(envTrainingModpack);
	}

	inline std::atomic<bool>& TrainingModpackCliFlagStorage() noexcept
	{
		static std::atomic<bool> flag{ false };
		return flag;
	}

	inline void SetTrainingModpackCliFlag(bool enabled) noexcept
	{
		TrainingModpackCliFlagStorage().store(enabled, std::memory_order_release);
	}

	inline bool IsTrainingModpackCliFlagSet() noexcept
	{
		return TrainingModpackCliFlagStorage().load(std::memory_order_acquire);
	}

	inline bool IsTrainingModpackActiveFromProcess() noexcept
	{
		return IsTrainingModpackLaunchEnv(
			IsTrainingModpackCliFlagSet(),
			std::getenv("FORGLORY_OFFLINE_TRAINING_MODPACK"));
	}

	inline constexpr bool ShouldPinOnlineConsoleLanguageToEnglish(
		bool isForGloryEnabled,
		bool isReplayOrSpectate,
		const char* envForGloryOnline,
		const char* envForGloryMatchmaking,
		const char* envForGloryBootToOnline,
		bool cliTrainingModpack = false,
		const char* envTrainingModpack = nullptr) noexcept
	{
		if (IsTrainingModpackLaunchEnv(cliTrainingModpack, envTrainingModpack))
			return false;
		if (!isForGloryEnabled)
			return false;
		if (isReplayOrSpectate)
			return true;
		if (IsExplicitlyFalseEnvValue(envForGloryOnline))
		{
			return IsTruthyEnvValue(envForGloryMatchmaking) ||
			       IsTruthyEnvValue(envForGloryBootToOnline);
		}
		return true;
	}

	// True when launched in fail-closed offline-only mode:
	//   1. Highest precedence: --training-modpack CLI flag or truthy FORGLORY_OFFLINE_TRAINING_MODPACK
	//      UNCONDITIONALLY forces offline-only regardless of FORGLORY_ONLINE, FORGLORY_MATCHMAKING,
	//      FORGLORY_BOOT_TO_ONLINE, FORGLORY_ACCOUNT_TOKEN, FORGLORY_MODE, or replay/spectate flags.
	//   2. Standard offline launch: FORGLORY_ONLINE=0 with matchmaking and boot-to-online disabled
	//      and not replay/spectate.
	// In this mode local Smash 4 modes, Mii Trophy FFL fallback, SaveUnlock, SoundSettings,
	// and OfflineInputDelay stay fully functional while ZERO outbound MM/NAT/HTTP/Chat network
	// services start.
	inline constexpr bool IsExplicitOfflineOnlyLaunchEnv(
		bool isReplayOrSpectate,
		const char* envForGloryOnline,
		const char* envForGloryMatchmaking,
		const char* envForGloryBootToOnline,
		bool cliTrainingModpack = false,
		const char* envTrainingModpack = nullptr) noexcept
	{
		if (IsTrainingModpackLaunchEnv(cliTrainingModpack, envTrainingModpack))
			return true;
		if (isReplayOrSpectate)
			return false;
		if (!IsExplicitlyFalseEnvValue(envForGloryOnline))
			return false;
		return !IsTruthyEnvValue(envForGloryMatchmaking) &&
		       !IsTruthyEnvValue(envForGloryBootToOnline);
	}

	inline constexpr uint32_t ResolvePersistedConsoleLanguageRaw(
		uint32_t currentLangRaw,
		bool isOnlinePinned,
		bool hasPersistedLang,
		uint32_t persistedLangRaw,
		uint32_t englishLangRaw = 1u) noexcept
	{
		if (isOnlinePinned && hasPersistedLang && currentLangRaw == englishLangRaw)
			return persistedLangRaw;
		return currentLangRaw;
	}

	// Authoritative RankedSssPlugin stage-decision dispatch predicate:
	// fires ONCE as soon as afterStageLocked is true with a valid stageId, including
	// pre-locked single-starter Room strike rulesets where beforeStageLocked was already true.
	inline constexpr bool ShouldNotifyRankedSssStageDecided(
		bool afterStageLocked,
		bool alreadyReported,
		uint16_t decidedStageId,
		uint16_t invalidStageId = 0xFFFFu) noexcept
	{
		return afterStageLocked && !alreadyReported && decidedStageId != invalidStageId;
	}

	// Authoritative CoreBackend single-starter Game 1 auto-decision predicate:
	// mirrors RankedStageStrikeState::enter_game1_starter_strike when a custom Room
	// ruleset has exactly 1 starter and an empty strike pattern.
	inline constexpr bool ShouldAutoDecideSingleStarterGame1(
		bool bayoActive,
		bool anyonePicks,
		bool freePickAllStages,
		uint32_t game,
		size_t starterCount,
		size_t strikePatternSize) noexcept
	{
		return !bayoActive &&
		       !anyonePicks &&
		       !freePickAllStages &&
		       game == 1u &&
		       starterCount == 1u &&
		       strikePatternSize == 0u;
	}

	// Room Bar focus MUST be released whenever entering Native Room Rules (RuleSequenceScene)
	// or exiting Native Room Rules back to Room CSS so the CSS cursor is never trapped in
	// Room Bar Priority 2 after editing/viewing Rules.
	inline constexpr bool ShouldClearRoomBarFocusForNativeRules(
		bool enteringNativeRules,
		bool exitingToCss) noexcept
	{
		return enteringNativeRules || exitingToCss;
	}

	// Authoritative Game 2+ stage pool builder for StageSetupBeginCustom:
	// preserves starter-first order, appends every extra counterpick (deduplicated),
	// and appends explicit Omega counterpicks (deduplicated) when !freePickAllStages.
	// Mirrors StageSetupBegin() and RankedSssPlugin so disjoint Room rulesets (e.g. 4xM 5
	// starters + 5 extra counterpicks, Vanilla 5 starters + 4 counterpicks, or starters-only
	// custom rulesets with empty counterpicks) never drop starters or retain stale hardcoded
	// Vanilla defaults on Game 2+.
	inline std::vector<uint8_t> BuildStageSetupCounterpickPool(
		const std::vector<uint8_t>& starters,
		const std::vector<uint16_t>& extraCounterpicks,
		const std::vector<uint8_t>& omegaStages,
		bool freePickAllStages)
	{
		std::vector<uint8_t> pool;
		pool.reserve(starters.size() + extraCounterpicks.size() + (freePickAllStages ? 0u : omegaStages.size()));
		auto pushUnique = [&](uint8_t s8) {
			if (std::find(pool.begin(), pool.end(), s8) == pool.end())
				pool.push_back(s8);
		};
		for (uint8_t s : starters)
			pushUnique(s);
		for (uint16_t cp : extraCounterpicks)
			pushUnique(static_cast<uint8_t>(cp & 0xFFu));
		if (!freePickAllStages)
		{
			for (uint8_t om : omegaStages)
				pushUnique(om);
		}
		return pool;
	}

	// Resolve the authoritative local room slot once a RoomRoster snapshot has been received:
	// - When the latest RoomRoster matched our own connectCode (rosterMatchedLocalSlot in [0, maxPlayers)),
	//   that slot is strictly authoritative over g_mmClient.room_local_slot(), whose value comes from
	//   unacknowledged UDP RoomReply packets that can be dropped, reordered, or rate-limited on
	//   slot compaction (e.g. a peer leaves and slot 2 compacts to slot 1).
	// - Otherwise fall back to mmReplyLocalSlot when valid, or -1 if unknown.
	inline constexpr int ResolveAuthoritativeRoomLocalSlot(
		bool hasAuthoritativeRoster,
		int rosterMatchedLocalSlot,
		int mmReplyLocalSlot,
		int maxPlayers = 8) noexcept
	{
		if (hasAuthoritativeRoster && rosterMatchedLocalSlot >= 0 && rosterMatchedLocalSlot < maxPlayers)
			return rosterMatchedLocalSlot;
		if (mmReplyLocalSlot >= 0 && mmReplyLocalSlot < maxPlayers)
			return mmReplyLocalSlot;
		return -1;
	}

	// Accept strictly newer RoomRoster packets (incomingSeq > lastSeq) as well as equal-seq
	// RoomRoster packets (incomingSeq == lastSeq) when an optimistic local/host slot mutation
	// (e.g. RoomSetSitOut) is awaiting server reconciliation so a rejected/ignored action snaps
	// back to server-authoritative state in 1 RTT instead of lingering until an unrelated seq++.
	inline constexpr bool ShouldAcceptRoomRosterPacket(
		bool hasSnapshot,
		bool sameRoomCode,
		uint32_t incomingSeq,
		uint32_t lastSeq,
		bool optimisticSlotMutationPending) noexcept
	{
		if (incomingSeq == 0u)
			return false;
		if (!hasSnapshot || !sameRoomCode)
			return true;
		if (incomingSeq > lastSeq)
			return true;
		return optimisticSlotMutationPending && incomingSeq == lastSeq;
	}
} // namespace ForGloryOnline::Hygiene
