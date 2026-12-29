#pragma once

// BrawlOnline Rules::Cross / Rules::Follow / Rules::All early-input suggestion policy filter.
//
// Keeps dependencies/wiiunet byte-identical across engines (G4.4) while bringing exact
// BrawlOnline InputSuggest.cpp Rules::Cross parity to Cemu-Poyo WiiuNetAdapter:
//   - Cross (default for Smash4CrossplayHpad): sends ONLY on meaningful button or
//     action-line crossings (Smash4HpadClassifier's full stick/C-stick/trigger map),
//     eliminating non-crossing 2 ms analog follow-up UDP traffic (BrawlOnline PR #70).
//   - Follow (default for WholeCatalogueVpad): crossings + 2 ms throttled follow-ups
//     after a crossing on the same frame (BrawlOnline PR #67 for coarse generic games).
//   - All: any button edge immediately, plus at most 3 analog-only updates per frame.
//   - Runtime env override for benchmarking: FORGLORY_EARLY_RULES=cross|follow|all.

#include "wiiunet/early_input_core.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace Rollback
{
	enum class EarlySuggestRuleMode : uint8_t
	{
		Cross = 0,  // BrawlOnline Rules::Cross (default for Smash 4 HPAD)
		Follow = 1, // BrawlOnline Rules::Follow (default for generic VPAD)
		All = 2,    // BrawlOnline Rules::All (buttons + <= 3 analog updates / frame)
	};

	inline bool ParseEarlySuggestRuleMode(const char* raw, EarlySuggestRuleMode& out) noexcept
	{
		if (!raw || !raw[0])
			return false;
		char buf[16]{};
		size_t n = 0u;
		for (size_t i = 0u; raw[i] != '\0'; ++i)
		{
			const unsigned char c = static_cast<unsigned char>(raw[i]);
			if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
				continue;
			if (n + 1u >= sizeof(buf))
				return false;
			buf[n++] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
		}
		buf[n] = '\0';
		if (std::strcmp(buf, "cross") == 0)
		{
			out = EarlySuggestRuleMode::Cross;
			return true;
		}
		if (std::strcmp(buf, "follow") == 0)
		{
			out = EarlySuggestRuleMode::Follow;
			return true;
		}
		if (std::strcmp(buf, "all") == 0)
		{
			out = EarlySuggestRuleMode::All;
			return true;
		}
		return false;
	}

	inline EarlySuggestRuleMode ResolveEarlySuggestRuleMode(bool isSmash4HpadMode,
	                                                        const char* envOverride = nullptr) noexcept
	{
		EarlySuggestRuleMode parsed = EarlySuggestRuleMode::Cross;
		if (ParseEarlySuggestRuleMode(envOverride, parsed))
			return parsed;
		return isSmash4HpadMode ? EarlySuggestRuleMode::Cross : EarlySuggestRuleMode::Follow;
	}

	inline EarlySuggestRuleMode ResolveLiveEarlySuggestRuleMode(bool isSmash4HpadMode) noexcept
	{
#if defined(_MSC_VER)
		char* buf = nullptr;
		size_t len = 0u;
		if (_dupenv_s(&buf, &len, "FORGLORY_EARLY_RULES") == 0 && buf != nullptr)
		{
			const EarlySuggestRuleMode mode = ResolveEarlySuggestRuleMode(isSmash4HpadMode, buf);
			std::free(buf);
			return mode;
		}
		return ResolveEarlySuggestRuleMode(isSmash4HpadMode, nullptr);
#else
		return ResolveEarlySuggestRuleMode(isSmash4HpadMode, std::getenv("FORGLORY_EARLY_RULES"));
#endif
	}

	inline const char* EarlySuggestRuleModeName(EarlySuggestRuleMode mode) noexcept
	{
		switch (mode)
		{
		case EarlySuggestRuleMode::Cross:
			return "cross";
		case EarlySuggestRuleMode::Follow:
			return "follow";
		case EarlySuggestRuleMode::All:
			return "all";
		default:
			return "cross";
		}
	}

	class EarlySuggestFilter
	{
	public:
		static constexpr int kMaxAnalogPerFrame = 3; // BrawlOnline ANALOG_PER_FRAME

		void Configure(uint8_t inputSize,
		               const wiiunet::InputClassifierVTable* vtable,
		               EarlySuggestRuleMode mode) noexcept
		{
			m_inputSize = (inputSize == 0u || inputSize > wiiunet::kMaxInputBytes)
				? wiiunet::kDefaultInputBytes
				: inputSize;
			m_vtable = vtable;
			m_mode = mode;
			m_throttle.configure(m_inputSize, m_vtable);
		}

		void SetMode(EarlySuggestRuleMode mode) noexcept { m_mode = mode; }
		EarlySuggestRuleMode Mode() const noexcept { return m_mode; }

		void ResetFrame(int32_t targetFrame, const uint8_t* baseline) noexcept
		{
			m_targetFrame = targetFrame;
			m_lastSent.fill(0u);
			if (baseline)
				std::memcpy(m_lastSent.data(), baseline, m_inputSize);
			m_hasSent = false;
			m_analogSent = 0;
			m_throttle.reset_frame(targetFrame, baseline);
		}

		bool ShouldSend(int64_t nowNs,
		                const uint8_t* now,
		                wiiunet::EarlyRules edgeRules,
		                bool& outIsFollowUp) noexcept
		{
			outIsFollowUp = false;
			if (!now)
				return false;

			if (m_mode == EarlySuggestRuleMode::Follow)
			{
				const bool send = m_throttle.should_send(nowNs, now, edgeRules, outIsFollowUp);
				if (send)
				{
					std::memcpy(m_lastSent.data(), now, m_inputSize);
					m_hasSent = true;
					if (outIsFollowUp)
						++m_followUpsSent;
					else
						++m_crossingsSent;
				}
				else
				{
					++m_heldBack;
				}
				return send;
			}

			if (std::memcmp(now, m_lastSent.data(), m_inputSize) == 0)
			{
				++m_heldBack;
				return false;
			}

			if (m_mode == EarlySuggestRuleMode::Cross)
			{
				if (!wiiunet::eval_meaningful_change(m_vtable, m_inputSize, now, m_lastSent.data(), edgeRules))
				{
					++m_heldBack;
					return false;
				}
				outIsFollowUp = m_hasSent;
				m_hasSent = true;
				std::memcpy(m_lastSent.data(), now, m_inputSize);
				++m_crossingsSent;
				return true;
			}

			// EarlySuggestRuleMode::All (BrawlOnline Rules::All):
			// Always allow button changes (first 2 bytes on 8B Smash4Pad or 4 bytes on 14B VPAD),
			// and cap pure-analog updates to kMaxAnalogPerFrame per frame.
			const size_t buttonBytes = (m_inputSize >= 14u) ? 4u : ((m_inputSize >= 2u) ? 2u : 1u);
			const bool buttonsDiffer = (std::memcmp(now, m_lastSent.data(), buttonBytes) != 0);
			if (!buttonsDiffer && m_analogSent >= kMaxAnalogPerFrame)
			{
				++m_heldBack;
				return false;
			}
			outIsFollowUp = m_hasSent;
			m_hasSent = true;
			if (!buttonsDiffer)
				++m_analogSent;
			std::memcpy(m_lastSent.data(), now, m_inputSize);
			++m_crossingsSent;
			return true;
		}

		int32_t TargetFrame() const noexcept { return m_targetFrame; }
		bool HasSent() const noexcept { return m_hasSent; }
		uint64_t CrossingsSent() const noexcept { return m_crossingsSent; }
		uint64_t FollowUpsSent() const noexcept { return m_followUpsSent; }
		uint64_t HeldBack() const noexcept { return m_heldBack; }

	private:
		uint8_t m_inputSize = wiiunet::kDefaultInputBytes;
		const wiiunet::InputClassifierVTable* m_vtable = nullptr;
		EarlySuggestRuleMode m_mode = EarlySuggestRuleMode::Cross;
		int32_t m_targetFrame = -1;
		std::array<uint8_t, wiiunet::kMaxInputBytes> m_lastSent{};
		bool m_hasSent = false;
		int m_analogSent = 0;
		wiiunet::GenericFollowUpThrottle m_throttle{};
		uint64_t m_crossingsSent = 0u;
		uint64_t m_followUpsSent = 0u;
		uint64_t m_heldBack = 0u;
	};
} // namespace Rollback
