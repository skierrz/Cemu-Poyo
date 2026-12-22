#pragma once

// Cold-boot matchmaking queue gate for Smash 4 Online.
//
// Cemu-Poyo cannot accept a match handover until Online CSS reaches steady state
// and captures Rollback::BaseSnapshot. Sending SM4M QueueJoin before BaseSnapshot
// is ready lets a fast-booting opponent (e.g. 4glory-jit) pair while Cemu-Poyo is
// still booting and time out the pre-match P2P handshake.
//
// This pure state machine defers SM4M QueueJoin until hasBaseSnapshot == true,
// suppresses PracticeScene entry for deferred cold-boot searches so the player
// stays on Online CSS, deduplicates repeated requests (last-write-wins), and
// guarantees at-most-once dispatch with clean cancellation.

#include <string>
#include <utility>

namespace Smash4Online
{
	enum class QueueDispatchAction
	{
		DispatchNow = 0,
		DeferUntilBaseSnapshot = 1,
	};

	template <typename ModeT>
	class DeferredMatchmakingQueueGate
	{
	public:
		QueueDispatchAction Request(bool hasBaseSnapshot, ModeT mode, const std::string& connectCode, bool allowPracticeQueue)
		{
			if (!hasBaseSnapshot)
			{
				m_pending = true;
				m_mode = mode;
				m_connectCode = connectCode;
				// Never yank a deferred cold-boot / menu search directly into PracticeScene
				// when CSS BaseSnapshot finishes; keep the player on Online CSS.
				m_allowPracticeQueue = false;
				return QueueDispatchAction::DeferUntilBaseSnapshot;
			}
			Clear();
			(void)allowPracticeQueue;
			return QueueDispatchAction::DispatchNow;
		}

		bool TakeIfReady(bool hasBaseSnapshot, ModeT& modeOut, std::string& connectCodeOut, bool& allowPracticeQueueOut)
		{
			if (!m_pending || !hasBaseSnapshot)
				return false;
			modeOut = m_mode;
			connectCodeOut = std::move(m_connectCode);
			allowPracticeQueueOut = m_allowPracticeQueue;
			Clear();
			return true;
		}

		void Clear() noexcept
		{
			m_pending = false;
			m_mode = ModeT{};
			m_connectCode.clear();
			m_allowPracticeQueue = false;
		}

		bool IsPending() const noexcept { return m_pending; }
		ModeT PendingMode() const noexcept { return m_mode; }
		const std::string& PendingConnectCode() const noexcept { return m_connectCode; }
		bool PendingAllowPracticeQueue() const noexcept { return m_allowPracticeQueue; }

	private:
		bool m_pending = false;
		ModeT m_mode{};
		std::string m_connectCode;
		bool m_allowPracticeQueue = false;
	};
} // namespace Smash4Online
