#pragma once

// Pure C++20 policy, fingerprint builder, crash-safe monotonic state machine,
// bounded LRU JSON cache, 16x16 4-quadrant pixel oracle, and sidecar JSON
// builder for the empirical Vulkan shader compatibility self-probe.
//
// Intentionally free of heavy Cemu runtime dependencies so standalone unit
// tests can exhaustively verify every DAG transition, crash breadcrumb path,
// cache invariant, pixel-oracle rejection, and sidecar contract directly.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanDeviceConfig.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace VulkanShaderProbe
{
	inline constexpr uint32_t kShaderProbeSchemaVersion = 2u;
	inline constexpr uint32_t kVulkanShaderProbeCacheSchemaVersion = kShaderProbeSchemaVersion;
	inline constexpr uint32_t kSidecarSchemaVersion = 1u;
	inline constexpr size_t kMaxCacheEntries = 8u;
	inline constexpr size_t kMaxCacheFileBytes = 32768u; // 32 KiB hard cap
	inline constexpr uint32_t kProbeWidth = 16u;
	inline constexpr uint32_t kProbeHeight = 16u;
	inline constexpr size_t kProbeReadbackBytes = static_cast<size_t>(kProbeWidth) * kProbeHeight * 4u;
	inline constexpr uint64_t kProbeFenceTimeoutNs = 2000ull * 1000ull * 1000ull; // 2000 ms
	inline constexpr uint64_t kMaxFastLinkUs = 25000ull; // 25 ms fast-link threshold
	inline constexpr uint64_t kMaxTelemetryProbeTimeUs = 60000000ull; // 60 s sanity cap
	inline constexpr int kPixelToleranceLsb = 3;

	inline constexpr std::array<uint8_t, 4> kSentinelRgba = { 0x11u, 0x22u, 0x33u, 0xFFu };
	inline constexpr std::array<uint8_t, 4> kQuadRedRgba = { 220u, 40u, 40u, 255u };
	inline constexpr std::array<uint8_t, 4> kQuadGreenRgba = { 40u, 220u, 40u, 255u };
	inline constexpr std::array<uint8_t, 4> kQuadBlueRgba = { 40u, 80u, 220u, 255u };
	inline constexpr std::array<uint8_t, 4> kQuadYellowRgba = { 220u, 200u, 40u, 255u };
	inline constexpr std::array<uint8_t, 4> kQ1GreenRgba = { 40u, 220u, 40u, 255u };
	inline constexpr std::array<uint8_t, 4> kQ2CyanRgba = { 40u, 220u, 220u, 255u };
	inline constexpr std::array<uint8_t, 4> kQ3SrcRgba = { 200u, 100u, 200u, 255u };
	inline constexpr std::array<uint8_t, 4> kQ3ExpectedBlendedRgba = { 108u, 67u, 125u, 255u };

	// Strictly monotonic rung ordering: 0 (fastest) -> 1 (middle) -> 2 (safest).
	enum class ProbeTier : uint8_t
	{
		StatelessGplSpirv = 0,
		LegacyGpl = 1,
		Monolithic = 2,
	};

	enum class CacheStatus : uint8_t
	{
		InProgress = 0,
		Complete = 1,
	};

	enum class ProbeResult : uint8_t
	{
		PassStatelessGplSpirv = 0,
		PassLegacyGpl = 1,
		CachedStatelessGplSpirv = 2,
		CachedLegacyGpl = 3,
		CachedMonolithic = 4,
		DemotedLegacyGpl = 5,
		DemotedMonolithic = 6,
		CrashedRecoveredLegacyGpl = 7,
		CrashedRecoveredMonolithic = 8,
		SkippedUserOverride = 9,
		SkippedUnsupportedHw = 10,
		SkippedBrokenRadv = 11,
		SkippedDeviceFallback = 12,
	};

	enum class FallbackReason : uint8_t
	{
		None = 0,
		CrashedInProbe = 1,
		MissingEntryPoints = 2,
		VkResourceAllocFailed = 3,
		ShaderModuleCreateFailed = 4,
		PipelineLibCreateFailed = 5,
		PipelineLinkFailed = 6,
		SlowFastLink = 7,
		QueueSubmitFailed = 8,
		DeviceLost = 9,
		FenceTimeout = 10,
		Q0TexUvVaryings = 11,
		Q1EdsCullDepth = 12,
		Q2EdsTopoStencilKill = 13,
		Q3FoBlend = 14,
		LegacyQ0FastLink = 15,
		LegacyQ1LtoLink = 16,
		LegacySlowFastLink = 17,
		BrokenMesaRadv = 18,
		InjectedFault = 19,
	};

	inline constexpr const char* ProbeTierToString(ProbeTier tier) noexcept
	{
		switch (tier)
		{
		case ProbeTier::StatelessGplSpirv:
			return "stateless_gpl_spirv";
		case ProbeTier::LegacyGpl:
			return "legacy_gpl";
		case ProbeTier::Monolithic:
		default:
			return "monolithic";
		}
	}

	inline std::optional<ProbeTier> ParseProbeTier(std::string_view raw) noexcept
	{
		const std::string_view trimmed = VulkanGpl::TrimAsciiWhitespace(raw);
		if (trimmed == "stateless_gpl_spirv")
			return ProbeTier::StatelessGplSpirv;
		if (trimmed == "legacy_gpl")
			return ProbeTier::LegacyGpl;
		if (trimmed == "monolithic")
			return ProbeTier::Monolithic;
		return std::nullopt;
	}

	inline constexpr const char* CacheStatusToString(CacheStatus st) noexcept
	{
		return (st == CacheStatus::InProgress) ? "in_progress" : "complete";
	}

	inline std::optional<CacheStatus> ParseCacheStatus(std::string_view raw) noexcept
	{
		const std::string_view trimmed = VulkanGpl::TrimAsciiWhitespace(raw);
		if (trimmed == "in_progress")
			return CacheStatus::InProgress;
		if (trimmed == "complete")
			return CacheStatus::Complete;
		return std::nullopt;
	}

	inline constexpr const char* ProbeResultToString(ProbeResult r) noexcept
	{
		switch (r)
		{
		case ProbeResult::PassStatelessGplSpirv:
			return "pass_stateless_gpl_spirv";
		case ProbeResult::PassLegacyGpl:
			return "pass_legacy_gpl";
		case ProbeResult::CachedStatelessGplSpirv:
			return "cached_stateless_gpl_spirv";
		case ProbeResult::CachedLegacyGpl:
			return "cached_legacy_gpl";
		case ProbeResult::CachedMonolithic:
			return "cached_monolithic";
		case ProbeResult::DemotedLegacyGpl:
			return "demoted_legacy_gpl";
		case ProbeResult::DemotedMonolithic:
			return "demoted_monolithic";
		case ProbeResult::CrashedRecoveredLegacyGpl:
			return "crashed_recovered_legacy_gpl";
		case ProbeResult::CrashedRecoveredMonolithic:
			return "crashed_recovered_monolithic";
		case ProbeResult::SkippedUserOverride:
			return "skipped_user_override";
		case ProbeResult::SkippedUnsupportedHw:
			return "skipped_unsupported_hw";
		case ProbeResult::SkippedBrokenRadv:
			return "skipped_broken_radv";
		case ProbeResult::SkippedDeviceFallback:
			return "skipped_device_fallback";
		default:
			return "skipped_unsupported_hw";
		}
	}

	inline std::optional<ProbeResult> ParseProbeResult(std::string_view raw) noexcept
	{
		const std::string_view trimmed = VulkanGpl::TrimAsciiWhitespace(raw);
		if (trimmed == "pass_stateless_gpl_spirv") return ProbeResult::PassStatelessGplSpirv;
		if (trimmed == "pass_legacy_gpl") return ProbeResult::PassLegacyGpl;
		if (trimmed == "cached_stateless_gpl_spirv") return ProbeResult::CachedStatelessGplSpirv;
		if (trimmed == "cached_legacy_gpl") return ProbeResult::CachedLegacyGpl;
		if (trimmed == "cached_monolithic") return ProbeResult::CachedMonolithic;
		if (trimmed == "demoted_legacy_gpl") return ProbeResult::DemotedLegacyGpl;
		if (trimmed == "demoted_monolithic") return ProbeResult::DemotedMonolithic;
		if (trimmed == "crashed_recovered_legacy_gpl") return ProbeResult::CrashedRecoveredLegacyGpl;
		if (trimmed == "crashed_recovered_monolithic") return ProbeResult::CrashedRecoveredMonolithic;
		if (trimmed == "skipped_user_override") return ProbeResult::SkippedUserOverride;
		if (trimmed == "skipped_unsupported_hw") return ProbeResult::SkippedUnsupportedHw;
		if (trimmed == "skipped_broken_radv") return ProbeResult::SkippedBrokenRadv;
		if (trimmed == "skipped_device_fallback") return ProbeResult::SkippedDeviceFallback;
		return std::nullopt;
	}

	inline constexpr const char* FallbackReasonToString(FallbackReason reason) noexcept
	{
		switch (reason)
		{
		case FallbackReason::None:
			return "";
		case FallbackReason::CrashedInProbe:
			return "crashed_in_probe";
		case FallbackReason::MissingEntryPoints:
			return "missing_entry_points";
		case FallbackReason::VkResourceAllocFailed:
			return "vk_resource_alloc_failed";
		case FallbackReason::ShaderModuleCreateFailed:
			return "shader_module_create_failed";
		case FallbackReason::PipelineLibCreateFailed:
			return "pipeline_lib_create_failed";
		case FallbackReason::PipelineLinkFailed:
			return "pipeline_link_failed";
		case FallbackReason::SlowFastLink:
			return "slow_fast_link";
		case FallbackReason::QueueSubmitFailed:
			return "queue_submit_failed";
		case FallbackReason::DeviceLost:
			return "device_lost";
		case FallbackReason::FenceTimeout:
			return "fence_timeout";
		case FallbackReason::Q0TexUvVaryings:
			return "q0_tex_uv_varyings";
		case FallbackReason::Q1EdsCullDepth:
			return "q1_eds_cull_depth";
		case FallbackReason::Q2EdsTopoStencilKill:
			return "q2_eds_topo_stencil_kill";
		case FallbackReason::Q3FoBlend:
			return "q3_fo_blend";
		case FallbackReason::LegacyQ0FastLink:
			return "legacy_q0_fast_link";
		case FallbackReason::LegacyQ1LtoLink:
			return "legacy_q1_lto_link";
		case FallbackReason::LegacySlowFastLink:
			return "legacy_slow_fast_link";
		case FallbackReason::BrokenMesaRadv:
			return "broken_mesa_radv";
		case FallbackReason::InjectedFault:
			return "injected_fault";
		default:
			return "";
		}
	}

	inline std::optional<FallbackReason> ParseStrictFallbackReason(std::string_view raw) noexcept
	{
		const std::string_view trimmed = VulkanGpl::TrimAsciiWhitespace(raw);
		if (trimmed.empty()) return FallbackReason::None;
		if (trimmed == "crashed_in_probe") return FallbackReason::CrashedInProbe;
		if (trimmed == "missing_entry_points") return FallbackReason::MissingEntryPoints;
		if (trimmed == "vk_resource_alloc_failed") return FallbackReason::VkResourceAllocFailed;
		if (trimmed == "shader_module_create_failed") return FallbackReason::ShaderModuleCreateFailed;
		if (trimmed == "pipeline_lib_create_failed") return FallbackReason::PipelineLibCreateFailed;
		if (trimmed == "pipeline_link_failed") return FallbackReason::PipelineLinkFailed;
		if (trimmed == "slow_fast_link") return FallbackReason::SlowFastLink;
		if (trimmed == "queue_submit_failed") return FallbackReason::QueueSubmitFailed;
		if (trimmed == "device_lost") return FallbackReason::DeviceLost;
		if (trimmed == "fence_timeout") return FallbackReason::FenceTimeout;
		if (trimmed == "q0_tex_uv_varyings") return FallbackReason::Q0TexUvVaryings;
		if (trimmed == "q1_eds_cull_depth") return FallbackReason::Q1EdsCullDepth;
		if (trimmed == "q2_eds_topo_stencil_kill") return FallbackReason::Q2EdsTopoStencilKill;
		if (trimmed == "q3_fo_blend") return FallbackReason::Q3FoBlend;
		if (trimmed == "legacy_q0_fast_link") return FallbackReason::LegacyQ0FastLink;
		if (trimmed == "legacy_q1_lto_link") return FallbackReason::LegacyQ1LtoLink;
		if (trimmed == "legacy_slow_fast_link") return FallbackReason::LegacySlowFastLink;
		if (trimmed == "broken_mesa_radv") return FallbackReason::BrokenMesaRadv;
		if (trimmed == "injected_fault") return FallbackReason::InjectedFault;
		return std::nullopt;
	}

	inline FallbackReason ParseFallbackReasonOrInjected(std::string_view raw) noexcept
	{
		const std::string_view trimmed = VulkanGpl::TrimAsciiWhitespace(raw);
		if (trimmed.empty())
			return FallbackReason::None;
		if (auto strict = ParseStrictFallbackReason(trimmed); strict.has_value())
			return *strict;
		return FallbackReason::InjectedFault;
	}

	inline constexpr bool ReasonRequiresDeviceRecreate(FallbackReason reason) noexcept
	{
		return reason == FallbackReason::DeviceLost || reason == FallbackReason::FenceTimeout;
	}

	inline constexpr ProbeResult CachedResultForTier(ProbeTier tier) noexcept
	{
		switch (tier)
		{
		case ProbeTier::StatelessGplSpirv:
			return ProbeResult::CachedStatelessGplSpirv;
		case ProbeTier::LegacyGpl:
			return ProbeResult::CachedLegacyGpl;
		case ProbeTier::Monolithic:
		default:
			return ProbeResult::CachedMonolithic;
		}
	}

	inline bool IsForceProbeEnvEnabled(const char* rawValue) noexcept
	{
		if (rawValue == nullptr)
			return false;
		const std::string_view trimmed = VulkanGpl::TrimAsciiWhitespace(std::string_view(rawValue));
		return VulkanGpl::EqualsAsciiCaseInsensitive(trimmed, "force") ||
			trimmed == "1" ||
			VulkanGpl::EqualsAsciiCaseInsensitive(trimmed, "true") ||
			VulkanGpl::EqualsAsciiCaseInsensitive(trimmed, "yes");
	}

	// Parses CEMU_VK_PROBE_INJECT_FAIL=<spec>:
	// - Empty -> no fault injection.
	// - "reason1,reason2" -> injects reason1 on Rung 0 and reason2 on Rung 1.
	// - "legacy_*" -> injects injected_fault on Rung 0 and that legacy_* reason on Rung 1.
	// - "all:<reason>" -> injects <reason> on both Rung 0 and Rung 1.
	// - Any single non-legacy reason (e.g. "q0_tex_uv_varyings", "device_lost",
	//   "slow_fast_link", "fence_timeout") -> injects on Rung 0 only, letting Rung 1 run normally.
	struct FaultInjectionSpec
	{
		FallbackReason rung0Reason = FallbackReason::None;
		FallbackReason rung1Reason = FallbackReason::None;

		bool Active() const noexcept
		{
			return rung0Reason != FallbackReason::None || rung1Reason != FallbackReason::None;
		}
	};

	inline FaultInjectionSpec ParseFaultInjectionSpec(const char* rawValue) noexcept
	{
		FaultInjectionSpec spec{};
		if (rawValue == nullptr)
			return spec;
		const std::string_view trimmed = VulkanGpl::TrimAsciiWhitespace(std::string_view(rawValue));
		if (trimmed.empty())
			return spec;

		const size_t comma = trimmed.find(',');
		if (comma != std::string_view::npos)
		{
			const std::string_view r0 = VulkanGpl::TrimAsciiWhitespace(trimmed.substr(0, comma));
			const std::string_view r1 = VulkanGpl::TrimAsciiWhitespace(trimmed.substr(comma + 1));
			if (!r0.empty() && !VulkanGpl::EqualsAsciiCaseInsensitive(r0, "none"))
				spec.rung0Reason = ParseFallbackReasonOrInjected(r0);
			if (!r1.empty() && !VulkanGpl::EqualsAsciiCaseInsensitive(r1, "none"))
				spec.rung1Reason = ParseFallbackReasonOrInjected(r1);
			return spec;
		}

		if (trimmed.size() > 4u && VulkanGpl::EqualsAsciiCaseInsensitive(trimmed.substr(0, 4u), "all:"))
		{
			const FallbackReason r = ParseFallbackReasonOrInjected(trimmed.substr(4u));
			spec.rung0Reason = r;
			spec.rung1Reason = r;
			return spec;
		}

		const FallbackReason parsed = ParseFallbackReasonOrInjected(trimmed);
		if (parsed == FallbackReason::LegacyQ0FastLink ||
			parsed == FallbackReason::LegacyQ1LtoLink ||
			parsed == FallbackReason::LegacySlowFastLink)
		{
			spec.rung0Reason = FallbackReason::InjectedFault;
			spec.rung1Reason = parsed;
			return spec;
		}

		spec.rung0Reason = parsed;
		return spec;
	}

	struct DeviceFingerprint
	{
		uint32_t vendorId = 0u;
		uint32_t deviceId = 0u;
		uint32_t driverId = 0u;
		uint32_t driverVersion = 0u;
		uint32_t deviceApiVersion = 0u;
		bool runningUnderWine = false;
		uint32_t probeSchemaVersion = kShaderProbeSchemaVersion;
	};

	// Exact format:
	// {vendorId:hex}:{deviceId:hex}:{driverId:u32}:{driverVersion:hex}:{deviceApiVersion:hex}:{runningUnderWine:0|1}:{probeSchemaVersion:u32}
	inline std::string BuildFingerprintKey(const DeviceFingerprint& fp)
	{
		char buf[128]{};
		std::snprintf(
			buf,
			sizeof(buf),
			"%x:%x:%u:%x:%x:%u:%u",
			fp.vendorId,
			fp.deviceId,
			fp.driverId,
			fp.driverVersion,
			fp.deviceApiVersion,
			fp.runningUnderWine ? 1u : 0u,
			fp.probeSchemaVersion);
		return std::string(buf);
	}

	struct ProbeCacheEntry
	{
		std::string fingerprintKey;
		CacheStatus status = CacheStatus::Complete;
		int64_t updatedAtEpochMs = 0;
		ProbeTier probingMode = ProbeTier::Monolithic;
		ProbeTier activeMode = ProbeTier::Monolithic;
		bool fallbackActive = false;
		ProbeResult probeResult = ProbeResult::SkippedUnsupportedHw;
		FallbackReason fallbackReason = FallbackReason::None;
		uint64_t probeTimeUs = 0u;
	};

	struct ProbeCache
	{
		uint32_t schemaVersion = kShaderProbeSchemaVersion;
		std::vector<ProbeCacheEntry> entries;

		const ProbeCacheEntry* Find(std::string_view fingerprintKey) const noexcept
		{
			for (const auto& entry : entries)
			{
				if (entry.fingerprintKey == fingerprintKey)
					return &entry;
			}
			return nullptr;
		}
	};

	inline bool ExtractFiniteNonNegInt64(const picojson::object& obj, const char* key, int64_t& out) noexcept
	{
		auto it = obj.find(key);
		if (it == obj.end() || !it->second.is<double>())
			return false;
		const double d = it->second.get<double>();
		if (!std::isfinite(d) || d < 0.0 || d > 9.0e15)
			return false;
		out = static_cast<int64_t>(std::llround(d));
		return true;
	}

	inline bool ExtractFiniteNonNegUint64(const picojson::object& obj, const char* key, uint64_t& out) noexcept
	{
		int64_t tmp = 0;
		if (!ExtractFiniteNonNegInt64(obj, key, tmp) || tmp < 0)
			return false;
		out = static_cast<uint64_t>(tmp);
		return true;
	}

	inline void SortAndCapCacheEntries(ProbeCache& cache)
	{
		std::stable_sort(cache.entries.begin(), cache.entries.end(),
			[](const ProbeCacheEntry& a, const ProbeCacheEntry& b) {
				return a.updatedAtEpochMs > b.updatedAtEpochMs;
			});
		if (cache.entries.size() > kMaxCacheEntries)
			cache.entries.resize(kMaxCacheEntries);
	}

	inline void UpsertCacheEntry(ProbeCache& cache, ProbeCacheEntry entry)
	{
		cache.schemaVersion = kShaderProbeSchemaVersion;
		if (entry.fingerprintKey.empty())
			return;
		if (entry.probeTimeUs > kMaxTelemetryProbeTimeUs)
			entry.probeTimeUs = kMaxTelemetryProbeTimeUs;

		// Remove any existing entry for the same fingerprint so the updated entry
		// is placed first on equal timestamps.
		cache.entries.erase(
			std::remove_if(cache.entries.begin(), cache.entries.end(),
				[&](const ProbeCacheEntry& e) { return e.fingerprintKey == entry.fingerprintKey; }),
			cache.entries.end());
		cache.entries.insert(cache.entries.begin(), std::move(entry));
		SortAndCapCacheEntries(cache);
	}

	inline ProbeCache ParseProbeCacheJson(std::string_view jsonText)
	{
		ProbeCache cache{};
		if (jsonText.empty() || jsonText.size() > kMaxCacheFileBytes)
			return cache;

		picojson::value root;
		const std::string jsonCopy(jsonText);
		const std::string err = picojson::parse(root, jsonCopy);
		if (!err.empty() || !root.is<picojson::object>())
			return cache;

		const auto& rootObj = root.get<picojson::object>();
		uint64_t schemaVer = 0u;
		if (!ExtractFiniteNonNegUint64(rootObj, "schemaVersion", schemaVer) ||
			schemaVer != kShaderProbeSchemaVersion)
		{
			return cache;
		}

		auto entriesIt = rootObj.find("entries");
		if (entriesIt == rootObj.end() || !entriesIt->second.is<picojson::array>())
			return cache;

		for (const auto& item : entriesIt->second.get<picojson::array>())
		{
			if (!item.is<picojson::object>())
				continue;
			const auto& obj = item.get<picojson::object>();

			auto fpIt = obj.find("fingerprintKey");
			auto stIt = obj.find("status");
			if (fpIt == obj.end() || !fpIt->second.is<std::string>() ||
				stIt == obj.end() || !stIt->second.is<std::string>())
			{
				continue;
			}
			const std::string& fp = fpIt->second.get<std::string>();
			if (fp.empty() || fp.size() > 160u)
				continue;
			const auto parsedStatus = ParseCacheStatus(stIt->second.get<std::string>());
			if (!parsedStatus.has_value())
				continue;

			int64_t updatedAtMs = 0;
			if (!ExtractFiniteNonNegInt64(obj, "updatedAtEpochMs", updatedAtMs))
				updatedAtMs = 0;

			ProbeCacheEntry entry{};
			entry.fingerprintKey = fp;
			entry.status = *parsedStatus;
			entry.updatedAtEpochMs = updatedAtMs;

			if (auto it = obj.find("probingMode"); it != obj.end() && it->second.is<std::string>())
			{
				if (auto t = ParseProbeTier(it->second.get<std::string>()); t.has_value())
					entry.probingMode = *t;
				else
					entry.probingMode = ProbeTier::Monolithic;
			}
			if (auto it = obj.find("activeMode"); it != obj.end() && it->second.is<std::string>())
			{
				if (auto t = ParseProbeTier(it->second.get<std::string>()); t.has_value())
					entry.activeMode = *t;
				else
					entry.activeMode = ProbeTier::Monolithic;
			}
			if (auto it = obj.find("fallbackActive"); it != obj.end() && it->second.is<bool>())
				entry.fallbackActive = it->second.get<bool>();
			if (auto it = obj.find("probeResult"); it != obj.end() && it->second.is<std::string>())
			{
				if (auto r = ParseProbeResult(it->second.get<std::string>()); r.has_value())
					entry.probeResult = *r;
			}
			if (auto it = obj.find("fallbackReason"); it != obj.end() && it->second.is<std::string>())
			{
				if (auto r = ParseStrictFallbackReason(it->second.get<std::string>()); r.has_value())
					entry.fallbackReason = *r;
			}
			uint64_t probeUs = 0u;
			if (ExtractFiniteNonNegUint64(obj, "probeTimeUs", probeUs))
				entry.probeTimeUs = std::min<uint64_t>(probeUs, kMaxTelemetryProbeTimeUs);

			// Deduplicate keeping the newest timestamp for each fingerprintKey.
			bool replaced = false;
			for (auto& existing : cache.entries)
			{
				if (existing.fingerprintKey == entry.fingerprintKey)
				{
					if (entry.updatedAtEpochMs >= existing.updatedAtEpochMs)
						existing = std::move(entry);
					replaced = true;
					break;
				}
			}
			if (!replaced)
				cache.entries.push_back(std::move(entry));
		}

		SortAndCapCacheEntries(cache);
		return cache;
	}

	inline std::string SerializeProbeCacheJson(const ProbeCache& cache)
	{
		ProbeCache bounded = cache;
		bounded.schemaVersion = kShaderProbeSchemaVersion;
		SortAndCapCacheEntries(bounded);

		while (true)
		{
			picojson::object root;
			root["schemaVersion"] = picojson::value(static_cast<double>(kShaderProbeSchemaVersion));
			picojson::array arr;
			arr.reserve(bounded.entries.size());
			for (const auto& entry : bounded.entries)
			{
				picojson::object o;
				o["fingerprintKey"] = picojson::value(entry.fingerprintKey);
				o["status"] = picojson::value(std::string(CacheStatusToString(entry.status)));
				o["updatedAtEpochMs"] = picojson::value(static_cast<double>(std::max<int64_t>(0, entry.updatedAtEpochMs)));
				o["probingMode"] = picojson::value(std::string(ProbeTierToString(entry.probingMode)));
				o["activeMode"] = picojson::value(std::string(ProbeTierToString(entry.activeMode)));
				o["fallbackActive"] = picojson::value(entry.fallbackActive);
				o["probeResult"] = picojson::value(std::string(ProbeResultToString(entry.probeResult)));
				o["fallbackReason"] = picojson::value(std::string(FallbackReasonToString(entry.fallbackReason)));
				o["probeTimeUs"] = picojson::value(static_cast<double>(std::min<uint64_t>(entry.probeTimeUs, kMaxTelemetryProbeTimeUs)));
				arr.emplace_back(std::move(o));
			}
			root["entries"] = picojson::value(std::move(arr));

			std::string out = picojson::value(std::move(root)).serialize();
			if (out.size() <= kMaxCacheFileBytes || bounded.entries.empty())
				return out;
			bounded.entries.pop_back();
		}
	}

	// ---- Strict Monotonic Hardware/Driver Safety Ceiling ----

	struct ProbeSafetyCeilingInput
	{
		VkDriverId driverId = static_cast<VkDriverId>(0);
		uint32_t driverVersion = 0u;
		uint32_t vendorId = 0u;
		uint32_t deviceId = 0u;
		bool runningUnderWine = false;
		bool preTuringNvidia = false;
		bool hwCanStatelessGpl = false;
		bool hwCanLegacyGpl = false;
	};

	// Computes the strict monotonic safety ceiling (maximum allowed rung) from the
	// proven 0.3.42 hardware/driver allowlist policy.
	// Ordering: StatelessGplSpirv (0) < LegacyGpl (1) < Monolithic (2).
	// The empirical probe may ONLY demote to a safer (numerically higher) tier
	// and may NEVER promote above this ceiling.
	inline ProbeTier ComputeMaxAllowedProbeTier(const ProbeSafetyCeilingInput& in) noexcept
	{
		// 1. Driver allowlist gate (AMD Windows proprietary & open-source, Intel Windows/Mesa,
		//    Apple/MoltenVK, Wine, broken Mesa RADV 25.3.0..26.0.4, and all unverified drivers)
		//    -> strictly Monolithic (Rung 2).
		if (!VulkanGpl::IsDriverAllowedForAutoGpl(in.driverId, in.driverVersion, in.runningUnderWine))
			return ProbeTier::Monolithic;

		// 1b. Pre-Pascal NVIDIA (Kepler GK1xx and Maxwell GM10x/GM20x, deviceId < 0x1B00
		//     excluding Pascal Tesla GP100 0x15F7..0x15F9) -> strictly Monolithic (Rung 2).
		//     Legacy GPL causes first-launch VK_ERROR_DEVICE_LOST on Maxwell GPUs
		//     (GTX 960, GTX 980 Ti), while consumer Pascal GTX 1000+ retains LegacyGpl.
		if (VulkanDeviceConfig::IsPrePascalNvidia(in.driverId, in.vendorId, in.deviceId))
			return ProbeTier::Monolithic;

		// 2. Pre-Turing NVIDIA (Pascal GTX 1000, !shaderFloat16) and NVIDIA R570..R589
		//    (570.00..589.99) -> ceiling is LegacyGpl (Rung 1); never test or promote to Rung 0.
		const bool nvidiaR570ToR589 =
			VulkanDeviceConfig::IsBrokenNvidiaR570ToR589Driver(in.driverId, in.driverVersion, in.vendorId);
		if (in.preTuringNvidia || nvidiaR570ToR589)
			return in.hwCanLegacyGpl ? ProbeTier::LegacyGpl : ProbeTier::Monolithic;

		// 3. Verified Turing+ NVIDIA (outside R570..R589, shaderFloat16) and non-broken
		//    Linux Mesa RADV -> ceiling is StatelessGplSpirv (Rung 0) when HW supports it.
		if (in.hwCanStatelessGpl)
			return ProbeTier::StatelessGplSpirv;
		if (in.hwCanLegacyGpl)
			return ProbeTier::LegacyGpl;
		return ProbeTier::Monolithic;
	}

	inline constexpr ProbeTier ClampTierToCeiling(ProbeTier tier, ProbeTier maxAllowedTier) noexcept
	{
		return (static_cast<uint8_t>(tier) < static_cast<uint8_t>(maxAllowedTier))
			? maxAllowedTier
			: tier;
	}

	// ---- Phase A (Pre-Device) Strictly Monotonic State Machine ----

	struct PreDevicePolicyInput
	{
		VulkanDeviceConfig::ResolvedDeviceConfig resolvedConfig{};
		bool hwCanStatelessGpl = false;
		bool hwCanLegacyGpl = false;
		bool isBrokenMesaRadv = false;
		bool userOverride = false;
		bool forceReprobe = false;
		ProbeTier maxAllowedTier = ProbeTier::Monolithic;
		std::optional<ProbeCacheEntry> cachedEntry;
	};

	struct PreDeviceDecision
	{
		bool runLiveProbe = false;
		ProbeTier targetTier = ProbeTier::Monolithic;
		ProbeTier maxAllowedTier = ProbeTier::Monolithic;
		bool priorCrashRecovered = false;
		bool commitCacheImmediately = false;
		bool writeSidecarImmediately = false;
		ProbeResult finalResult = ProbeResult::SkippedUnsupportedHw;
		FallbackReason fallbackReason = FallbackReason::None;
		bool fallbackActive = false;
	};

	inline PreDeviceDecision EvaluatePreDevicePolicy(const PreDevicePolicyInput& in) noexcept
	{
		PreDeviceDecision d{};

		if (in.userOverride)
		{
			d.runLiveProbe = false;
			d.writeSidecarImmediately = true;
			d.fallbackActive = false;
			d.finalResult = ProbeResult::SkippedUserOverride;
			d.fallbackReason = FallbackReason::None;
			if (in.resolvedConfig.stateless_gpl)
				d.targetTier = ProbeTier::StatelessGplSpirv;
			else if (in.resolvedConfig.legacy_gpl)
				d.targetTier = ProbeTier::LegacyGpl;
			else
				d.targetTier = ProbeTier::Monolithic;
			d.maxAllowedTier = d.targetTier;
			return d;
		}

		if (in.isBrokenMesaRadv)
		{
			d.runLiveProbe = false;
			d.commitCacheImmediately = true;
			d.writeSidecarImmediately = true;
			d.targetTier = ProbeTier::Monolithic;
			d.maxAllowedTier = ProbeTier::Monolithic;
			d.finalResult = ProbeResult::SkippedBrokenRadv;
			d.fallbackReason = FallbackReason::BrokenMesaRadv;
			d.fallbackActive = false;
			return d;
		}

		ProbeTier ceiling = in.maxAllowedTier;
		if (ceiling == ProbeTier::StatelessGplSpirv && !in.hwCanStatelessGpl)
			ceiling = in.hwCanLegacyGpl ? ProbeTier::LegacyGpl : ProbeTier::Monolithic;
		if (ceiling == ProbeTier::LegacyGpl && !in.hwCanLegacyGpl)
			ceiling = ProbeTier::Monolithic;
		d.maxAllowedTier = ceiling;

		// Safety ceiling is Monolithic (AMD Windows, Intel Windows, Apple/MoltenVK,
		// Wine, unverified drivers, or HW without GPL): skip the 16x16 probe completely
		// (0 us), run monolithic cleanly, never set fallbackActive=true, and flush clean
		// v2 cache + sidecar to clear any stale v1 state from 0.3.43.
		if (ceiling == ProbeTier::Monolithic)
		{
			d.runLiveProbe = false;
			d.commitCacheImmediately = true;
			d.writeSidecarImmediately = true;
			d.targetTier = ProbeTier::Monolithic;
			d.finalResult = ProbeResult::SkippedUnsupportedHw;
			d.fallbackReason = FallbackReason::None;
			d.fallbackActive = false;
			return d;
		}

		if (!in.forceReprobe && in.cachedEntry.has_value())
		{
			const ProbeCacheEntry& entry = *in.cachedEntry;
			if (entry.status == CacheStatus::Complete)
			{
				ProbeTier clamped = ClampTierToCeiling(entry.activeMode, ceiling);
				if (clamped == ProbeTier::StatelessGplSpirv && !in.hwCanStatelessGpl)
					clamped = in.hwCanLegacyGpl ? ProbeTier::LegacyGpl : ProbeTier::Monolithic;
				if (clamped == ProbeTier::LegacyGpl && !in.hwCanLegacyGpl)
					clamped = ProbeTier::Monolithic;

				d.runLiveProbe = false;
				d.writeSidecarImmediately = true;
				d.targetTier = clamped;
				d.finalResult = CachedResultForTier(clamped);
				d.fallbackReason = entry.fallbackReason;
				d.fallbackActive = entry.fallbackActive || (entry.fallbackReason != FallbackReason::None);
				return d;
			}

			// Crash-safe recovery from an unfinished in_progress breadcrumb:
			// strictly monotonic demotion so the same rung can never crash twice.
			d.priorCrashRecovered = true;
			d.fallbackReason = FallbackReason::CrashedInProbe;
			d.fallbackActive = true;
			if (entry.probingMode == ProbeTier::StatelessGplSpirv &&
				ceiling == ProbeTier::StatelessGplSpirv &&
				in.hwCanLegacyGpl)
			{
				d.targetTier = ProbeTier::LegacyGpl;
				d.runLiveProbe = true;
				d.commitCacheImmediately = false;
				d.writeSidecarImmediately = false;
				return d;
			}

			// Crashed in legacy_gpl (or ceiling is legacy_gpl, or no legacy_gpl hw support)
			// -> demote all the way to monolithic and commit immediately.
			d.targetTier = ProbeTier::Monolithic;
			d.runLiveProbe = false;
			d.commitCacheImmediately = true;
			d.writeSidecarImmediately = true;
			d.finalResult = ProbeResult::CrashedRecoveredMonolithic;
			return d;
		}

		// Cold boot or explicit CEMU_VK_PROBE=force -> start at safety ceiling
		// (NEVER promote above maxAllowedTier).
		d.runLiveProbe = true;
		d.targetTier = ceiling;
		return d;
	}

	inline void ApplyPreDeviceTierToConfig(
		ProbeTier targetTier,
		bool explicitDynamicRendering,
		VulkanDeviceConfig::ResolvedDeviceConfig& cfg) noexcept
	{
		switch (targetTier)
		{
		case ProbeTier::StatelessGplSpirv:
			break;
		case ProbeTier::LegacyGpl:
			VulkanDeviceConfig::DemoteConfigToLegacyGpl(cfg, explicitDynamicRendering);
			break;
		case ProbeTier::Monolithic:
		default:
			VulkanDeviceConfig::DemoteConfigToMonolithic(cfg, explicitDynamicRendering);
			break;
		}
	}

	// ---- Phase B (Post-Probe) Strictly Monotonic Step Transition ----

	struct PostProbeStepInput
	{
		ProbeTier probedTier = ProbeTier::StatelessGplSpirv;
		ProbeTier maxAllowedTier = ProbeTier::Monolithic;
		bool passed = false;
		FallbackReason stepFailureReason = FallbackReason::None;
		bool hwCanStatelessGpl = false;
		bool hwCanLegacyGpl = false;
		bool priorCrashRecovered = false;
		FallbackReason priorFailureReason = FallbackReason::None;
	};

	struct PostProbeStepDecision
	{
		bool finished = true;
		ProbeTier nextTier = ProbeTier::Monolithic;
		bool fallbackActive = false;
		ProbeResult finalResult = ProbeResult::DemotedMonolithic;
		FallbackReason finalFallbackReason = FallbackReason::None;
	};

	inline PostProbeStepDecision EvaluatePostProbeStep(const PostProbeStepInput& in) noexcept
	{
		PostProbeStepDecision out{};
		if (in.probedTier == ProbeTier::StatelessGplSpirv)
		{
			// Defensive ceiling guard: never allow promoting above maxAllowedTier.
			if (static_cast<uint8_t>(in.maxAllowedTier) > static_cast<uint8_t>(ProbeTier::StatelessGplSpirv))
			{
				if (in.maxAllowedTier == ProbeTier::LegacyGpl && in.hwCanLegacyGpl)
				{
					out.finished = false;
					out.nextTier = ProbeTier::LegacyGpl;
					out.fallbackActive = false;
					out.finalFallbackReason = FallbackReason::None;
					return out;
				}
				out.finished = true;
				out.nextTier = ProbeTier::Monolithic;
				out.fallbackActive = false;
				out.finalResult = ProbeResult::SkippedUnsupportedHw;
				out.finalFallbackReason = FallbackReason::None;
				return out;
			}

			if (in.passed)
			{
				out.finished = true;
				out.nextTier = ProbeTier::StatelessGplSpirv;
				out.fallbackActive = false;
				out.finalResult = ProbeResult::PassStatelessGplSpirv;
				out.finalFallbackReason = FallbackReason::None;
				return out;
			}

			// Rung 0 failed -> strictly monotonic demotion.
			if (in.hwCanLegacyGpl)
			{
				out.finished = false;
				out.nextTier = ProbeTier::LegacyGpl;
				out.fallbackActive = true;
				out.finalFallbackReason = in.stepFailureReason;
				return out;
			}

			out.finished = true;
			out.nextTier = ProbeTier::Monolithic;
			out.fallbackActive = true;
			out.finalResult = ProbeResult::DemotedMonolithic;
			out.finalFallbackReason = in.stepFailureReason;
			return out;
		}

		if (in.probedTier == ProbeTier::LegacyGpl)
		{
			// Defensive ceiling guard: never allow LegacyGpl when ceiling is Monolithic.
			if (in.maxAllowedTier == ProbeTier::Monolithic)
			{
				out.finished = true;
				out.nextTier = ProbeTier::Monolithic;
				out.fallbackActive = false;
				out.finalResult = ProbeResult::SkippedUnsupportedHw;
				out.finalFallbackReason = FallbackReason::None;
				return out;
			}

			if (in.passed)
			{
				out.finished = true;
				out.nextTier = ProbeTier::LegacyGpl;
				if (in.priorCrashRecovered)
				{
					out.fallbackActive = true;
					out.finalResult = ProbeResult::CrashedRecoveredLegacyGpl;
					out.finalFallbackReason = FallbackReason::CrashedInProbe;
				}
				else if (in.priorFailureReason != FallbackReason::None)
				{
					// Demoted from Rung 0 after a real Rung 0 probe failure.
					out.fallbackActive = true;
					out.finalResult = ProbeResult::DemotedLegacyGpl;
					out.finalFallbackReason = in.priorFailureReason;
				}
				else
				{
					// Clean ceiling-capped LegacyGpl pass (e.g. Pre-Turing NVIDIA, NVIDIA R570..R589,
					// or HW without stateless GPL): never spam warning toast.
					out.fallbackActive = false;
					out.finalResult = ProbeResult::PassLegacyGpl;
					out.finalFallbackReason = FallbackReason::None;
				}
				return out;
			}

			// Rung 1 failed -> demote to monolithic.
			out.finished = true;
			out.nextTier = ProbeTier::Monolithic;
			out.fallbackActive = true;
			out.finalResult = ProbeResult::DemotedMonolithic;
			out.finalFallbackReason = (in.stepFailureReason != FallbackReason::None)
				? in.stepFailureReason
				: in.priorFailureReason;
			return out;
		}

		out.finished = true;
		out.nextTier = ProbeTier::Monolithic;
		out.fallbackActive = (in.priorFailureReason != FallbackReason::None) || in.priorCrashRecovered;
		out.finalResult = in.priorCrashRecovered
			? ProbeResult::CrashedRecoveredMonolithic
			: ProbeResult::DemotedMonolithic;
		out.finalFallbackReason = in.priorFailureReason;
		return out;
	}

	// ---- Runtime VK_ERROR_DEVICE_LOST Self-Demotion Policy ----

	struct RuntimeDeviceLostDemotionInput
	{
		bool userOverride = false;
		ProbeTier activeTier = ProbeTier::Monolithic;
		bool hwCanLegacyGpl = false;
		ProbeTier maxAllowedTier = ProbeTier::Monolithic;
	};

	struct RuntimeDeviceLostDemotionDecision
	{
		bool shouldDemote = false;
		ProbeTier nextTier = ProbeTier::Monolithic;
		ProbeResult probeResult = ProbeResult::CrashedRecoveredMonolithic;
		FallbackReason fallbackReason = FallbackReason::DeviceLost;
		bool fallbackActive = true;
	};

	// Pure policy for runtime VK_ERROR_DEVICE_LOST self-demotion:
	// - Triggers only in Auto mode (!userOverride) when activeTier is StatelessGplSpirv or LegacyGpl.
	// - Demotes strictly monotonically by one rung so the next launch self-heals automatically.
	inline RuntimeDeviceLostDemotionDecision EvaluateRuntimeDeviceLostDemotion(
		const RuntimeDeviceLostDemotionInput& in) noexcept
	{
		RuntimeDeviceLostDemotionDecision out{};
		if (in.userOverride)
			return out;

		if (in.activeTier == ProbeTier::StatelessGplSpirv)
		{
			out.shouldDemote = true;
			out.fallbackReason = FallbackReason::DeviceLost;
			out.fallbackActive = true;
			const bool canStepToLegacy =
				in.hwCanLegacyGpl &&
				static_cast<uint8_t>(in.maxAllowedTier) <= static_cast<uint8_t>(ProbeTier::LegacyGpl);
			if (canStepToLegacy)
			{
				out.nextTier = ProbeTier::LegacyGpl;
				out.probeResult = ProbeResult::CrashedRecoveredLegacyGpl;
			}
			else
			{
				out.nextTier = ProbeTier::Monolithic;
				out.probeResult = ProbeResult::CrashedRecoveredMonolithic;
			}
			return out;
		}

		if (in.activeTier == ProbeTier::LegacyGpl)
		{
			out.shouldDemote = true;
			out.nextTier = ProbeTier::Monolithic;
			out.probeResult = ProbeResult::CrashedRecoveredMonolithic;
			out.fallbackReason = FallbackReason::DeviceLost;
			out.fallbackActive = true;
			return out;
		}

		return out;
	}

	// ---- 16x16 4-Quadrant Pixel Oracle (+-3 LSB Tolerance) ----

	struct PixelCheckResult
	{
		bool ok = false;
		FallbackReason failureReason = FallbackReason::None;
		uint32_t failX = 0u;
		uint32_t failY = 0u;
		std::array<uint8_t, 4> expectedRgba{};
		std::array<uint8_t, 4> actualRgba{};
	};

	inline bool PixelMatchesWithTolerance(
		const uint8_t* rgba16x16,
		uint32_t x,
		uint32_t y,
		const std::array<uint8_t, 4>& expected,
		std::array<uint8_t, 4>& outActual,
		int toleranceLsb = kPixelToleranceLsb) noexcept
	{
		const size_t idx = (static_cast<size_t>(y) * kProbeWidth + x) * 4u;
		outActual = { rgba16x16[idx + 0], rgba16x16[idx + 1], rgba16x16[idx + 2], rgba16x16[idx + 3] };
		for (size_t c = 0; c < 4u; ++c)
		{
			const int diff = static_cast<int>(outActual[c]) - static_cast<int>(expected[c]);
			if (diff < -toleranceLsb || diff > toleranceLsb)
				return false;
		}
		return true;
	}

	inline PixelCheckResult VerifyRung0ProbePixels(const uint8_t* rgba16x16, size_t byteSize) noexcept
	{
		PixelCheckResult res{};
		if (!rgba16x16 || byteSize < kProbeReadbackBytes)
		{
			res.ok = false;
			res.failureReason = FallbackReason::Q0TexUvVaryings;
			return res;
		}

		struct CheckPoint
		{
			uint32_t x;
			uint32_t y;
			std::array<uint8_t, 4> expected;
			FallbackReason reason;
		};

		const std::array<CheckPoint, 8> checks = {{
			// Q0 [0..7, 0..7]: 4-quadrant texture + sparse smooth/noperspective/flat varyings + UINT/half decode + dynamic UBOs
			{ 2u, 2u, kQuadRedRgba, FallbackReason::Q0TexUvVaryings },
			{ 5u, 2u, kQuadGreenRgba, FallbackReason::Q0TexUvVaryings },
			{ 2u, 5u, kQuadBlueRgba, FallbackReason::Q0TexUvVaryings },
			{ 5u, 5u, kQuadYellowRgba, FallbackReason::Q0TexUvVaryings },
			// Q1 [8..15, 0..7]: EDS1/2 depth test + back-face cull + front-face + rasterizer discard
			{ 11u, 3u, kQ1GreenRgba, FallbackReason::Q1EdsCullDepth },
			// Q2 [0..7, 8..15]: EDS1 topology switch to TRIANGLE_STRIP + OpKill + stencil REPLACE/EQUAL 0x5A
			{ 2u, 11u, kSentinelRgba, FallbackReason::Q2EdsTopoStencilKill },
			{ 5u, 11u, kQ2CyanRgba, FallbackReason::Q2EdsTopoStencilKill },
			// Q3 [8..15, 8..15]: FO constant-alpha blend (0.5) of (200,100,200,255) over sentinel (17,34,51,255)
			{ 11u, 11u, kQ3ExpectedBlendedRgba, FallbackReason::Q3FoBlend },
		}};

		for (const auto& cp : checks)
		{
			std::array<uint8_t, 4> actual{};
			if (!PixelMatchesWithTolerance(rgba16x16, cp.x, cp.y, cp.expected, actual))
			{
				res.ok = false;
				res.failureReason = cp.reason;
				res.failX = cp.x;
				res.failY = cp.y;
				res.expectedRgba = cp.expected;
				res.actualRgba = actual;
				return res;
			}
		}

		res.ok = true;
		res.failureReason = FallbackReason::None;
		return res;
	}

	inline PixelCheckResult VerifyRung1ProbePixels(
		const uint8_t* rgba16x16,
		size_t byteSize,
		bool checkLtoQuadrant) noexcept
	{
		PixelCheckResult res{};
		if (!rgba16x16 || byteSize < kProbeReadbackBytes)
		{
			res.ok = false;
			res.failureReason = FallbackReason::LegacyQ0FastLink;
			return res;
		}

		struct CheckPoint
		{
			uint32_t x;
			uint32_t y;
			std::array<uint8_t, 4> expected;
			FallbackReason reason;
		};

		const std::array<CheckPoint, 4> q0Checks = {{
			{ 2u, 2u, kQuadRedRgba, FallbackReason::LegacyQ0FastLink },
			{ 5u, 2u, kQuadGreenRgba, FallbackReason::LegacyQ0FastLink },
			{ 2u, 5u, kQuadBlueRgba, FallbackReason::LegacyQ0FastLink },
			{ 5u, 5u, kQuadYellowRgba, FallbackReason::LegacyQ0FastLink },
		}};

		for (const auto& cp : q0Checks)
		{
			std::array<uint8_t, 4> actual{};
			if (!PixelMatchesWithTolerance(rgba16x16, cp.x, cp.y, cp.expected, actual))
			{
				res.ok = false;
				res.failureReason = cp.reason;
				res.failX = cp.x;
				res.failY = cp.y;
				res.expectedRgba = cp.expected;
				res.actualRgba = actual;
				return res;
			}
		}

		if (checkLtoQuadrant)
		{
			const std::array<CheckPoint, 4> q1Checks = {{
				{ 10u, 2u, kQuadRedRgba, FallbackReason::LegacyQ1LtoLink },
				{ 13u, 2u, kQuadGreenRgba, FallbackReason::LegacyQ1LtoLink },
				{ 10u, 5u, kQuadBlueRgba, FallbackReason::LegacyQ1LtoLink },
				{ 13u, 5u, kQuadYellowRgba, FallbackReason::LegacyQ1LtoLink },
			}};

			for (const auto& cp : q1Checks)
			{
				std::array<uint8_t, 4> actual{};
				if (!PixelMatchesWithTolerance(rgba16x16, cp.x, cp.y, cp.expected, actual))
				{
					res.ok = false;
					res.failureReason = cp.reason;
					res.failX = cp.x;
					res.failY = cp.y;
					res.expectedRgba = cp.expected;
					res.actualRgba = actual;
					return res;
				}
			}
		}

		res.ok = true;
		res.failureReason = FallbackReason::None;
		return res;
	}

	// ---- Sidecar JSON Builder (gpu-shader-fallback.json) ----

	struct GpuShaderFallbackSidecar
	{
		uint32_t schemaVersion = kSidecarSchemaVersion;
		uint32_t probeSchemaVersion = kShaderProbeSchemaVersion;
		int64_t updatedAtEpochMs = 0;
		bool fallbackActive = false;
		bool userOverride = false;
		std::string fingerprintKey;
		std::string gpuName;
		std::string driverVersion;
		std::string requestedMode = "auto";
		std::string activeMode = "monolithic";
		ProbeResult probeResult = ProbeResult::SkippedUnsupportedHw;
		FallbackReason fallbackReason = FallbackReason::None;
		uint64_t probeTimeUs = 0u;
	};

	inline std::string BuildGpuShaderFallbackSidecarJson(const GpuShaderFallbackSidecar& s)
	{
		picojson::object o;
		o["schemaVersion"] = picojson::value(static_cast<double>(s.schemaVersion));
		o["probeSchemaVersion"] = picojson::value(static_cast<double>(s.probeSchemaVersion));
		o["updatedAtEpochMs"] = picojson::value(static_cast<double>(std::max<int64_t>(0, s.updatedAtEpochMs)));
		o["fallbackActive"] = picojson::value(s.fallbackActive);
		o["userOverride"] = picojson::value(s.userOverride);
		o["fingerprintKey"] = picojson::value(s.fingerprintKey);
		o["gpuName"] = picojson::value(s.gpuName);
		o["driverVersion"] = picojson::value(s.driverVersion);
		o["requestedMode"] = picojson::value(s.requestedMode);
		o["activeMode"] = picojson::value(s.activeMode);
		o["probeResult"] = picojson::value(std::string(ProbeResultToString(s.probeResult)));
		o["fallbackReason"] = picojson::value(std::string(FallbackReasonToString(s.fallbackReason)));
		o["probeTimeUs"] = picojson::value(static_cast<double>(std::min<uint64_t>(s.probeTimeUs, kMaxTelemetryProbeTimeUs)));
		return picojson::value(std::move(o)).serialize();
	}

	inline ProbeCacheEntry BuildRuntimeDeviceLostCacheEntry(
		std::string_view fingerprintKey,
		ProbeTier failedTier,
		const RuntimeDeviceLostDemotionDecision& dec,
		int64_t epochMs)
	{
		ProbeCacheEntry entry{};
		entry.fingerprintKey = std::string(fingerprintKey);
		entry.status = CacheStatus::Complete;
		entry.updatedAtEpochMs = std::max<int64_t>(0, epochMs);
		entry.probingMode = failedTier;
		entry.activeMode = dec.nextTier;
		entry.fallbackActive = dec.fallbackActive;
		entry.probeResult = dec.probeResult;
		entry.fallbackReason = dec.fallbackReason;
		entry.probeTimeUs = 0u;
		return entry;
	}

	inline GpuShaderFallbackSidecar BuildRuntimeDeviceLostSidecar(
		std::string_view fingerprintKey,
		std::string_view gpuName,
		std::string_view driverVersion,
		std::string_view requestedMode,
		const RuntimeDeviceLostDemotionDecision& dec,
		int64_t epochMs)
	{
		GpuShaderFallbackSidecar sc{};
		sc.schemaVersion = kSidecarSchemaVersion;
		sc.probeSchemaVersion = kShaderProbeSchemaVersion;
		sc.updatedAtEpochMs = std::max<int64_t>(0, epochMs);
		sc.fallbackActive = dec.fallbackActive;
		sc.userOverride = false;
		sc.fingerprintKey = std::string(fingerprintKey);
		sc.gpuName = std::string(gpuName);
		sc.driverVersion = std::string(driverVersion);
		sc.requestedMode = requestedMode.empty() ? std::string("auto") : std::string(requestedMode);
		sc.activeMode = std::string(ProbeTierToString(dec.nextTier));
		sc.probeResult = dec.probeResult;
		sc.fallbackReason = dec.fallbackReason;
		sc.probeTimeUs = 0u;
		return sc;
	}
}
