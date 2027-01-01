#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Rollback
{
	// Lock-free table of guest OSThread_t virtual addresses belonging to rollback-free /
	// host-wall-clock audio threads (e.g. AXIst, nus::DeviceUpdateThread, bnfa stream loader).
	// During active gameplay rollback with wall-clock audio pacing (RollbackAudioClockPacer),
	// host wall-clock audio top-ups wake these threads asymmetrically across peers; excluding
	// them from g_virtualCycles accumulation and deterministic core LCG stepping prevents
	// asymmetric virtual-clock drift relative to g_nextVsyncCycle while leaving all
	// deterministic gameplay threads 100% untouched.
	class ExcludedAudioThreadGuard
	{
	public:
		static constexpr size_t kMaxThreads = 8u;

		void SetExcludedThreads(std::span<const uint32_t> threadVas) noexcept
		{
			size_t n = 0u;
			for (uint32_t va : threadVas)
			{
				if (va == 0u)
					continue;
				bool dup = false;
				for (size_t i = 0u; i < n; ++i)
				{
					if (m_vas[i].load(std::memory_order_relaxed) == va)
					{
						dup = true;
						break;
					}
				}
				if (!dup && n < kMaxThreads)
					m_vas[n++].store(va, std::memory_order_relaxed);
			}
			for (size_t i = n; i < kMaxThreads; ++i)
				m_vas[i].store(0u, std::memory_order_relaxed);
			m_count.store(n, std::memory_order_release);
		}

		void Clear() noexcept
		{
			m_count.store(0u, std::memory_order_release);
			for (size_t i = 0u; i < kMaxThreads; ++i)
				m_vas[i].store(0u, std::memory_order_relaxed);
		}

		bool IsExcluded(uint32_t threadGuestVa) const noexcept
		{
			const size_t n = m_count.load(std::memory_order_acquire);
			if (n == 0u || threadGuestVa == 0u)
				return false;
			for (size_t i = 0u; i < n; ++i)
			{
				if (m_vas[i].load(std::memory_order_relaxed) == threadGuestVa)
					return true;
			}
			return false;
		}

		size_t Count() const noexcept
		{
			return m_count.load(std::memory_order_acquire);
		}

	private:
		std::array<std::atomic<uint32_t>, kMaxThreads> m_vas{};
		std::atomic<size_t> m_count{ 0u };
	};

	// Pure timeslice cycle-advance decision matching coreinit_Thread.cpp __OSStoreThread:
	// returns true iff the ending timeslice should advance g_virtualCycles.
	inline bool ShouldAdvanceVirtualCyclesForTimeslice(
		bool rollbackActive,
		bool parallelCore2,
		uint32_t assignedCoreIndex,
		uint32_t threadGuestVa,
		const ExcludedAudioThreadGuard& audioGuard) noexcept
	{
		if (!rollbackActive)
			return false;
		if (parallelCore2 && assignedCoreIndex == 2u)
			return false;
		if (audioGuard.IsExcluded(threadGuestVa))
			return false;
		return true;
	}

	// Pure timeslice quantum-LCG bank decision matching coreinit_Thread.cpp __OSThreadStartTimeslice:
	// returns true iff the thread should step s_lehmer_lcg_audio instead of deterministic s_lehmer_lcg[coreIndex].
	inline bool ShouldUseAudioTimesliceLcgForTimeslice(
		bool rollbackActive,
		bool parallelCore2,
		uint32_t assignedCoreIndex,
		uint32_t threadGuestVa,
		const ExcludedAudioThreadGuard& audioGuard) noexcept
	{
		if (parallelCore2 && assignedCoreIndex == 2u)
			return true;
		return rollbackActive && audioGuard.IsExcluded(threadGuestVa);
	}
} // namespace Rollback
