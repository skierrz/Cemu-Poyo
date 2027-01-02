#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderProbePolicy.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define EXPECT_TRUE(x) Check((x), #x, __LINE__)
#define EXPECT_FALSE(x) Check(!(x), "!(" #x ")", __LINE__)
#define EXPECT_EQ(a, b) Check((a) == (b), #a " == " #b, __LINE__)

	void FillRect(
		std::array<uint8_t, VulkanShaderProbe::kProbeReadbackBytes>& fb,
		uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
		const std::array<uint8_t, 4>& rgba)
	{
		for (uint32_t y = y0; y < y1; ++y)
		{
			for (uint32_t x = x0; x < x1; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * VulkanShaderProbe::kProbeWidth + x) * 4u;
				fb[idx + 0] = rgba[0];
				fb[idx + 1] = rgba[1];
				fb[idx + 2] = rgba[2];
				fb[idx + 3] = rgba[3];
			}
		}
	}

	std::array<uint8_t, VulkanShaderProbe::kProbeReadbackBytes> BuildPassingRung0Framebuffer()
	{
		std::array<uint8_t, VulkanShaderProbe::kProbeReadbackBytes> fb{};
		FillRect(fb, 0, 0, 16, 16, VulkanShaderProbe::kSentinelRgba);
		// Q0: 4-quadrant texture
		FillRect(fb, 0, 0, 4, 4, VulkanShaderProbe::kQuadRedRgba);
		FillRect(fb, 4, 0, 8, 4, VulkanShaderProbe::kQuadGreenRgba);
		FillRect(fb, 0, 4, 4, 8, VulkanShaderProbe::kQuadBlueRgba);
		FillRect(fb, 4, 4, 8, 8, VulkanShaderProbe::kQuadYellowRgba);
		// Q1: Green depth/cull survivor
		FillRect(fb, 8, 0, 16, 8, VulkanShaderProbe::kQ1GreenRgba);
		// Q2: left half sentinel (OpKill), right half Cyan (stencil == 0x5A)
		FillRect(fb, 4, 8, 8, 16, VulkanShaderProbe::kQ2CyanRgba);
		// Q3: constant-alpha blended pixel over sentinel
		FillRect(fb, 8, 8, 16, 16, VulkanShaderProbe::kQ3ExpectedBlendedRgba);
		return fb;
	}

	std::array<uint8_t, VulkanShaderProbe::kProbeReadbackBytes> BuildPassingRung1Framebuffer(bool withLto)
	{
		std::array<uint8_t, VulkanShaderProbe::kProbeReadbackBytes> fb{};
		FillRect(fb, 0, 0, 16, 16, VulkanShaderProbe::kSentinelRgba);
		FillRect(fb, 0, 0, 4, 4, VulkanShaderProbe::kQuadRedRgba);
		FillRect(fb, 4, 0, 8, 4, VulkanShaderProbe::kQuadGreenRgba);
		FillRect(fb, 0, 4, 4, 8, VulkanShaderProbe::kQuadBlueRgba);
		FillRect(fb, 4, 4, 8, 8, VulkanShaderProbe::kQuadYellowRgba);
		if (withLto)
		{
			FillRect(fb, 8, 0, 12, 4, VulkanShaderProbe::kQuadRedRgba);
			FillRect(fb, 12, 0, 16, 4, VulkanShaderProbe::kQuadGreenRgba);
			FillRect(fb, 8, 4, 12, 8, VulkanShaderProbe::kQuadBlueRgba);
			FillRect(fb, 12, 4, 16, 8, VulkanShaderProbe::kQuadYellowRgba);
		}
		return fb;
	}

	VulkanDeviceConfig::ResolvedDeviceConfig BuildFullStatelessConfig()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.dynamic_rendering = true;
		ext.pipeline_library = true;
		ext.graphics_pipeline_library = true;
		ext.extended_dynamic_state = true;
		ext.extended_dynamic_state2 = true;

		VulkanDeviceConfig::QueriedFeatureSupport q{};
		q.instanceApiVersion = VK_API_VERSION_1_4;
		q.deviceApiVersion = VK_API_VERSION_1_4;
		q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
		q.driverVersion = (591u << 22) | (86u << 14);
		q.vendorId = 0x10DEu;
		q.deviceId = 0x2B85u;
		q.shaderFloat16Feature = true;
		q.requestStatelessGpl = true;
		q.empiricalProbeActive = true;
		q.dynamicRenderingFeature = true;
		q.extendedDynamicStateFeature = true;
		q.extendedDynamicState2Feature = true;
		q.maxVertexOutputComponents = 128u;
		q.maxFragmentInputComponents = 128u;
		q.graphicsPipelineLibraryFeature = true;
		q.graphicsPipelineLibraryFastLinkingProp = true;
		q.graphicsPipelineLibraryIndependentInterpProp = true;
		return VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
	}

	void TestFingerprintKeyExactFormatAndAllFieldInvalidation()
	{
		using namespace VulkanShaderProbe;

		DeviceFingerprint base{};
		base.vendorId = 0x10DEu;
		base.deviceId = 0x2B85u;
		base.driverId = static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
		base.driverVersion = 0x91938000u;
		base.deviceApiVersion = VK_MAKE_API_VERSION(0, 1, 4, 312);
		base.runningUnderWine = false;
		base.probeSchemaVersion = kShaderProbeSchemaVersion;

		const std::string baseKey = BuildFingerprintKey(base);
		EXPECT_EQ(kShaderProbeSchemaVersion, 2u);
		EXPECT_EQ(kVulkanShaderProbeCacheSchemaVersion, 2u);
		EXPECT_EQ(baseKey, std::string("10de:2b85:4:91938000:404138:0:2"));

		// Mutating EVERY single one of the 7 fields MUST produce a distinct key.
		std::set<std::string> keys;
		EXPECT_TRUE(keys.insert(baseKey).second);

		{ auto fp = base; fp.vendorId = 0x1002u; EXPECT_TRUE(keys.insert(BuildFingerprintKey(fp)).second); }
		{ auto fp = base; fp.deviceId = 0x24A0u; EXPECT_TRUE(keys.insert(BuildFingerprintKey(fp)).second); }
		{ auto fp = base; fp.driverId = static_cast<uint32_t>(VK_DRIVER_ID_AMD_PROPRIETARY); EXPECT_TRUE(keys.insert(BuildFingerprintKey(fp)).second); }
		{ auto fp = base; fp.driverVersion = 0x94E00000u; EXPECT_TRUE(keys.insert(BuildFingerprintKey(fp)).second); }
		{ auto fp = base; fp.deviceApiVersion = VK_MAKE_API_VERSION(0, 1, 3, 280); EXPECT_TRUE(keys.insert(BuildFingerprintKey(fp)).second); }
		{ auto fp = base; fp.runningUnderWine = true; EXPECT_TRUE(keys.insert(BuildFingerprintKey(fp)).second); }
		{ auto fp = base; fp.probeSchemaVersion = kShaderProbeSchemaVersion + 1u; EXPECT_TRUE(keys.insert(BuildFingerprintKey(fp)).second); }
		EXPECT_EQ(keys.size(), size_t{ 8 });
	}

	void TestAllMonotonicDagTransitionsAndCrashRecovery()
	{
		using namespace VulkanShaderProbe;

		const auto fullCfg = BuildFullStatelessConfig();
		EXPECT_TRUE(fullCfg.stateless_gpl);
		EXPECT_TRUE(fullCfg.hw_can_stateless_gpl);
		EXPECT_TRUE(fullCfg.hw_can_legacy_gpl);

		// 1. Cold boot -> Rung 0 -> Pass -> stateless_gpl_spirv
		{
			PreDevicePolicyInput in{};
			in.resolvedConfig = fullCfg;
			in.hwCanStatelessGpl = true;
			in.hwCanLegacyGpl = true;
			in.maxAllowedTier = ProbeTier::StatelessGplSpirv;
			const auto pre = EvaluatePreDevicePolicy(in);
			EXPECT_TRUE(pre.runLiveProbe);
			EXPECT_EQ(pre.targetTier, ProbeTier::StatelessGplSpirv);
			EXPECT_FALSE(pre.priorCrashRecovered);

			PostProbeStepInput s{};
			s.probedTier = ProbeTier::StatelessGplSpirv;
			s.maxAllowedTier = ProbeTier::StatelessGplSpirv;
			s.passed = true;
			s.hwCanStatelessGpl = true;
			s.hwCanLegacyGpl = true;
			const auto dec = EvaluatePostProbeStep(s);
			EXPECT_TRUE(dec.finished);
			EXPECT_EQ(dec.nextTier, ProbeTier::StatelessGplSpirv);
			EXPECT_FALSE(dec.fallbackActive);
			EXPECT_EQ(dec.finalResult, ProbeResult::PassStatelessGplSpirv);
			EXPECT_EQ(dec.finalFallbackReason, FallbackReason::None);
		}

		// 2. Cold boot -> Rung 0 fails (q0_tex_uv_varyings) -> Rung 1 passes -> demoted_legacy_gpl
		{
			PostProbeStepInput s0{};
			s0.probedTier = ProbeTier::StatelessGplSpirv;
			s0.maxAllowedTier = ProbeTier::StatelessGplSpirv;
			s0.passed = false;
			s0.stepFailureReason = FallbackReason::Q0TexUvVaryings;
			s0.hwCanStatelessGpl = true;
			s0.hwCanLegacyGpl = true;
			const auto d0 = EvaluatePostProbeStep(s0);
			EXPECT_FALSE(d0.finished);
			EXPECT_EQ(d0.nextTier, ProbeTier::LegacyGpl);
			EXPECT_TRUE(d0.fallbackActive);

			PostProbeStepInput s1{};
			s1.probedTier = ProbeTier::LegacyGpl;
			s1.maxAllowedTier = ProbeTier::StatelessGplSpirv;
			s1.passed = true;
			s1.hwCanStatelessGpl = true;
			s1.hwCanLegacyGpl = true;
			s1.priorFailureReason = FallbackReason::Q0TexUvVaryings;
			const auto d1 = EvaluatePostProbeStep(s1);
			EXPECT_TRUE(d1.finished);
			EXPECT_EQ(d1.nextTier, ProbeTier::LegacyGpl);
			EXPECT_TRUE(d1.fallbackActive);
			EXPECT_EQ(d1.finalResult, ProbeResult::DemotedLegacyGpl);
			EXPECT_EQ(d1.finalFallbackReason, FallbackReason::Q0TexUvVaryings);
		}

		// 3. Cold boot -> Rung 0 fails -> Rung 1 fails (legacy_q0_fast_link) -> demoted_monolithic
		{
			PostProbeStepInput s1{};
			s1.probedTier = ProbeTier::LegacyGpl;
			s1.maxAllowedTier = ProbeTier::StatelessGplSpirv;
			s1.passed = false;
			s1.stepFailureReason = FallbackReason::LegacyQ0FastLink;
			s1.hwCanStatelessGpl = true;
			s1.hwCanLegacyGpl = true;
			s1.priorFailureReason = FallbackReason::SlowFastLink;
			const auto d1 = EvaluatePostProbeStep(s1);
			EXPECT_TRUE(d1.finished);
			EXPECT_EQ(d1.nextTier, ProbeTier::Monolithic);
			EXPECT_TRUE(d1.fallbackActive);
			EXPECT_EQ(d1.finalResult, ProbeResult::DemotedMonolithic);
			EXPECT_EQ(d1.finalFallbackReason, FallbackReason::LegacyQ0FastLink);
		}

		// 4. Hardware only supports legacy_gpl (no stateless prereqs) -> passes cleanly with fallbackActive=false
		{
			PreDevicePolicyInput in{};
			in.resolvedConfig = fullCfg;
			in.hwCanStatelessGpl = false;
			in.hwCanLegacyGpl = true;
			in.maxAllowedTier = ProbeTier::LegacyGpl;
			const auto pre = EvaluatePreDevicePolicy(in);
			EXPECT_TRUE(pre.runLiveProbe);
			EXPECT_EQ(pre.targetTier, ProbeTier::LegacyGpl);

			PostProbeStepInput s1{};
			s1.probedTier = ProbeTier::LegacyGpl;
			s1.maxAllowedTier = ProbeTier::LegacyGpl;
			s1.passed = true;
			s1.hwCanStatelessGpl = false;
			s1.hwCanLegacyGpl = true;
			const auto d1 = EvaluatePostProbeStep(s1);
			EXPECT_TRUE(d1.finished);
			EXPECT_EQ(d1.nextTier, ProbeTier::LegacyGpl);
			EXPECT_FALSE(d1.fallbackActive);
			EXPECT_EQ(d1.finalResult, ProbeResult::PassLegacyGpl);
			EXPECT_EQ(d1.finalFallbackReason, FallbackReason::None);
		}

		// 5. Crash-breadcrumb double-crash prevention (finite DAG: stateless -> legacy -> monolithic)
		{
			// Launch 1 crashed during Rung 0 (stateless_gpl_spirv).
			ProbeCacheEntry crashRung0{};
			crashRung0.fingerprintKey = "1002:73df:3:800001:403000:0:2";
			crashRung0.status = CacheStatus::InProgress;
			crashRung0.probingMode = ProbeTier::StatelessGplSpirv;

			PreDevicePolicyInput launch2In{};
			launch2In.resolvedConfig = fullCfg;
			launch2In.hwCanStatelessGpl = true;
			launch2In.hwCanLegacyGpl = true;
			launch2In.maxAllowedTier = ProbeTier::StatelessGplSpirv;
			launch2In.cachedEntry = crashRung0;
			const auto launch2Pre = EvaluatePreDevicePolicy(launch2In);
			EXPECT_TRUE(launch2Pre.priorCrashRecovered);
			EXPECT_TRUE(launch2Pre.runLiveProbe);
			EXPECT_EQ(launch2Pre.targetTier, ProbeTier::LegacyGpl);
			EXPECT_EQ(launch2Pre.fallbackReason, FallbackReason::CrashedInProbe);
			EXPECT_TRUE(launch2Pre.fallbackActive);

			// Verify pre-device config strips dynamic_rendering/EDS1/EDS2 cleanly before vkCreateDevice!
			auto launch2Cfg = fullCfg;
			ApplyPreDeviceTierToConfig(launch2Pre.targetTier, false, launch2Cfg);
			EXPECT_FALSE(launch2Cfg.stateless_gpl);
			EXPECT_FALSE(launch2Cfg.dynamic_rendering);
			EXPECT_FALSE(launch2Cfg.extended_dynamic_state);
			EXPECT_FALSE(launch2Cfg.extended_dynamic_state2);
			EXPECT_TRUE(launch2Cfg.legacy_gpl);
			EXPECT_TRUE(launch2Cfg.graphics_pipeline_library);

			// If Launch 2 Rung 1 succeeds -> crashed_recovered_legacy_gpl.
			PostProbeStepInput l2Pass{};
			l2Pass.probedTier = ProbeTier::LegacyGpl;
			l2Pass.maxAllowedTier = ProbeTier::StatelessGplSpirv;
			l2Pass.passed = true;
			l2Pass.hwCanStatelessGpl = true;
			l2Pass.hwCanLegacyGpl = true;
			l2Pass.priorCrashRecovered = true;
			l2Pass.priorFailureReason = FallbackReason::CrashedInProbe;
			const auto l2PassDec = EvaluatePostProbeStep(l2Pass);
			EXPECT_TRUE(l2PassDec.finished);
			EXPECT_EQ(l2PassDec.finalResult, ProbeResult::CrashedRecoveredLegacyGpl);
			EXPECT_EQ(l2PassDec.finalFallbackReason, FallbackReason::CrashedInProbe);
			EXPECT_TRUE(l2PassDec.fallbackActive);

			// If Launch 2 ALSO crashed during Rung 1 (legacy_gpl) -> Launch 3 demotes straight to monolithic!
			ProbeCacheEntry crashRung1 = crashRung0;
			crashRung1.probingMode = ProbeTier::LegacyGpl;

			PreDevicePolicyInput launch3In = launch2In;
			launch3In.cachedEntry = crashRung1;
			const auto launch3Pre = EvaluatePreDevicePolicy(launch3In);
			EXPECT_TRUE(launch3Pre.priorCrashRecovered);
			EXPECT_FALSE(launch3Pre.runLiveProbe);
			EXPECT_TRUE(launch3Pre.commitCacheImmediately);
			EXPECT_TRUE(launch3Pre.writeSidecarImmediately);
			EXPECT_EQ(launch3Pre.targetTier, ProbeTier::Monolithic);
			EXPECT_EQ(launch3Pre.finalResult, ProbeResult::CrashedRecoveredMonolithic);
			EXPECT_EQ(launch3Pre.fallbackReason, FallbackReason::CrashedInProbe);
			EXPECT_TRUE(launch3Pre.fallbackActive);

			// Verify pre-device config strips GPL/pipeline_library cleanly before vkCreateDevice!
			auto launch3Cfg = fullCfg;
			ApplyPreDeviceTierToConfig(launch3Pre.targetTier, false, launch3Cfg);
			EXPECT_FALSE(launch3Cfg.stateless_gpl);
			EXPECT_FALSE(launch3Cfg.legacy_gpl);
			EXPECT_FALSE(launch3Cfg.graphics_pipeline_library);
			EXPECT_FALSE(launch3Cfg.pipeline_library);
			EXPECT_FALSE(launch3Cfg.dynamic_rendering);

			// Launch 4 sees complete monolithic cache -> 0 us warm hit, never probes again!
			ProbeCacheEntry completeMono{};
			completeMono.fingerprintKey = crashRung0.fingerprintKey;
			completeMono.status = CacheStatus::Complete;
			completeMono.activeMode = ProbeTier::Monolithic;
			completeMono.fallbackActive = true;
			completeMono.probeResult = ProbeResult::CrashedRecoveredMonolithic;
			completeMono.fallbackReason = FallbackReason::CrashedInProbe;

			PreDevicePolicyInput launch4In = launch2In;
			launch4In.cachedEntry = completeMono;
			const auto launch4Pre = EvaluatePreDevicePolicy(launch4In);
			EXPECT_FALSE(launch4Pre.runLiveProbe);
			EXPECT_EQ(launch4Pre.targetTier, ProbeTier::Monolithic);
			EXPECT_EQ(launch4Pre.finalResult, ProbeResult::CachedMonolithic);
			EXPECT_EQ(launch4Pre.fallbackReason, FallbackReason::CrashedInProbe);
			EXPECT_TRUE(launch4Pre.fallbackActive);

			// Explicit CEMU_VK_PROBE=force bypasses warm cache and re-probes at maxAllowedTier (Rung 0).
			PreDevicePolicyInput forceIn = launch4In;
			forceIn.forceReprobe = true;
			const auto forcePre = EvaluatePreDevicePolicy(forceIn);
			EXPECT_TRUE(forcePre.runLiveProbe);
			EXPECT_EQ(forcePre.targetTier, ProbeTier::StatelessGplSpirv);
		}

		// 6. User override, broken Mesa RADV guard (ceiling=Monolithic, fallbackActive=false), unsupported HW
		{
			PreDevicePolicyInput uo{};
			uo.resolvedConfig = fullCfg;
			uo.hwCanStatelessGpl = true;
			uo.hwCanLegacyGpl = true;
			uo.maxAllowedTier = ProbeTier::StatelessGplSpirv;
			uo.userOverride = true;
			const auto uoDec = EvaluatePreDevicePolicy(uo);
			EXPECT_FALSE(uoDec.runLiveProbe);
			EXPECT_FALSE(uoDec.fallbackActive);
			EXPECT_EQ(uoDec.finalResult, ProbeResult::SkippedUserOverride);

			PreDevicePolicyInput radv{};
			radv.resolvedConfig = fullCfg;
			radv.isBrokenMesaRadv = true;
			radv.maxAllowedTier = ProbeTier::Monolithic;
			const auto radvDec = EvaluatePreDevicePolicy(radv);
			EXPECT_FALSE(radvDec.runLiveProbe);
			EXPECT_FALSE(radvDec.fallbackActive);
			EXPECT_TRUE(radvDec.commitCacheImmediately);
			EXPECT_TRUE(radvDec.writeSidecarImmediately);
			EXPECT_EQ(radvDec.targetTier, ProbeTier::Monolithic);
			EXPECT_EQ(radvDec.finalResult, ProbeResult::SkippedBrokenRadv);
			EXPECT_EQ(radvDec.fallbackReason, FallbackReason::BrokenMesaRadv);

			PreDevicePolicyInput noHw{};
			noHw.hwCanStatelessGpl = false;
			noHw.hwCanLegacyGpl = false;
			noHw.maxAllowedTier = ProbeTier::Monolithic;
			const auto noHwDec = EvaluatePreDevicePolicy(noHw);
			EXPECT_FALSE(noHwDec.runLiveProbe);
			EXPECT_FALSE(noHwDec.fallbackActive);
			EXPECT_EQ(noHwDec.targetTier, ProbeTier::Monolithic);
			EXPECT_EQ(noHwDec.finalResult, ProbeResult::SkippedUnsupportedHw);
		}
	}

	void TestLruCacheCapAndCorruptJsonRecovery()
	{
		using namespace VulkanShaderProbe;

		// 1. Insert 12 entries -> oldest 4 evicted, newest 8 preserved in descending timestamp order.
		ProbeCache cache{};
		for (int i = 0; i < 12; ++i)
		{
			ProbeCacheEntry e{};
			e.fingerprintKey = "10de:2b85:4:" + std::to_string(1000 + i) + ":404000:0:1";
			e.status = CacheStatus::Complete;
			e.updatedAtEpochMs = 1744000000000LL + static_cast<int64_t>(i) * 1000LL;
			e.probingMode = ProbeTier::StatelessGplSpirv;
			e.activeMode = (i % 2 == 0) ? ProbeTier::StatelessGplSpirv : ProbeTier::LegacyGpl;
			e.fallbackActive = (i % 2 != 0);
			e.probeResult = (i % 2 == 0) ? ProbeResult::PassStatelessGplSpirv : ProbeResult::DemotedLegacyGpl;
			e.fallbackReason = (i % 2 == 0) ? FallbackReason::None : FallbackReason::Q0TexUvVaryings;
			e.probeTimeUs = 1500u + static_cast<uint64_t>(i) * 100u;
			UpsertCacheEntry(cache, std::move(e));
		}
		EXPECT_EQ(cache.entries.size(), kMaxCacheEntries);
		EXPECT_TRUE(cache.Find("10de:2b85:4:1000:404000:0:1") == nullptr);
		EXPECT_TRUE(cache.Find("10de:2b85:4:1003:404000:0:1") == nullptr);
		EXPECT_TRUE(cache.Find("10de:2b85:4:1004:404000:0:1") != nullptr);
		EXPECT_TRUE(cache.Find("10de:2b85:4:1011:404000:0:1") != nullptr);
		EXPECT_EQ(cache.entries[0].fingerprintKey, std::string("10de:2b85:4:1011:404000:0:1"));

		// Round-trip serialize -> parse preserves exact int64 timestamps (no scientific notation loss) & <= 32 KiB.
		const std::string json = SerializeProbeCacheJson(cache);
		EXPECT_TRUE(json.size() <= kMaxCacheFileBytes);
		EXPECT_TRUE(json.find("1744000011000") != std::string::npos);

		const ProbeCache parsed = ParseProbeCacheJson(json);
		EXPECT_EQ(parsed.entries.size(), kMaxCacheEntries);
		const auto* newest = parsed.Find("10de:2b85:4:1011:404000:0:1");
		EXPECT_TRUE(newest != nullptr);
		if (newest)
		{
			EXPECT_EQ(newest->status, CacheStatus::Complete);
			EXPECT_EQ(newest->updatedAtEpochMs, 1744000011000LL);
			EXPECT_EQ(newest->activeMode, ProbeTier::LegacyGpl);
			EXPECT_TRUE(newest->fallbackActive);
			EXPECT_EQ(newest->probeResult, ProbeResult::DemotedLegacyGpl);
			EXPECT_EQ(newest->fallbackReason, FallbackReason::Q0TexUvVaryings);
			EXPECT_EQ(newest->probeTimeUs, 2600u);
		}

		// 2. Updating an existing fingerprint does not duplicate and promotes to MRU.
		{
			ProbeCache c2 = parsed;
			ProbeCacheEntry updated = *c2.Find("10de:2b85:4:1004:404000:0:1");
			updated.updatedAtEpochMs = 1744000099000LL;
			updated.activeMode = ProbeTier::StatelessGplSpirv;
			updated.fallbackActive = false;
			updated.fallbackReason = FallbackReason::None;
			UpsertCacheEntry(c2, std::move(updated));
			EXPECT_EQ(c2.entries.size(), kMaxCacheEntries);
			EXPECT_EQ(c2.entries[0].fingerprintKey, std::string("10de:2b85:4:1004:404000:0:1"));
		}

		// 3. Corrupt / truncated / oversized / wrong-schema / v1-from-0.3.43 / hostile-number JSON recovery.
		EXPECT_TRUE(ParseProbeCacheJson("").entries.empty());
		EXPECT_TRUE(ParseProbeCacheJson("{not valid json").entries.empty());
		EXPECT_TRUE(ParseProbeCacheJson("[]").entries.empty());
		EXPECT_TRUE(ParseProbeCacheJson(R"({"schemaVersion":99,"entries":[]})").entries.empty());
		// Schema v1 cache from v0.3.43 (which cached pass_stateless_gpl_spirv on AMD Windows & NVIDIA R580)
		// MUST be rejected completely by the v2 reader!
		{
			const std::string legacyV1Poisoned =
				R"({"schemaVersion":1,"entries":[)"
				R"({"fingerprintKey":"1002:744c:1:682c002:404000:0:1","status":"complete","updatedAtEpochMs":1767290000000,"probingMode":"stateless_gpl_spirv","activeMode":"stateless_gpl_spirv","fallbackActive":false,"probeResult":"pass_stateless_gpl_spirv","fallbackReason":"","probeTimeUs":2100},)"
				R"({"fingerprintKey":"10de:2704:4:91540000:404138:0:1","status":"complete","updatedAtEpochMs":1767290001000,"probingMode":"stateless_gpl_spirv","activeMode":"stateless_gpl_spirv","fallbackActive":false,"probeResult":"pass_stateless_gpl_spirv","fallbackReason":"","probeTimeUs":1900})"
				R"(]})";
			EXPECT_TRUE(ParseProbeCacheJson(legacyV1Poisoned).entries.empty());
		}
		EXPECT_TRUE(ParseProbeCacheJson(R"({"schemaVersion":2,"entries":"bad"})").entries.empty());
		EXPECT_TRUE(ParseProbeCacheJson(R"({"schemaVersion":2,"entries":[{"fingerprintKey":"a","status":"complete","updatedAtEpochMs":1e309}]})").entries.empty());
		{
			std::string oversized(kMaxCacheFileBytes + 128u, ' ');
			EXPECT_TRUE(ParseProbeCacheJson(oversized).entries.empty());
		}
		// Partial corruption: malformed sibling entry skipped while valid v2 entry survives.
		{
			const std::string mixed =
				R"({"schemaVersion":2,"entries":[)"
				R"({"fingerprintKey":"","status":"complete"},)"
				R"({"fingerprintKey":"bad-status","status":"bogus"},)"
				R"({"fingerprintKey":"10de:2b85:4:1:404000:0:2","status":"in_progress","updatedAtEpochMs":1744000001234,"probingMode":"stateless_gpl_spirv","activeMode":"monolithic","fallbackActive":true,"probeResult":"crashed_recovered_legacy_gpl","fallbackReason":"crashed_in_probe","probeTimeUs":0})"
				R"(]})";
			const ProbeCache recovered = ParseProbeCacheJson(mixed);
			EXPECT_EQ(recovered.entries.size(), size_t{ 1 });
			EXPECT_EQ(recovered.schemaVersion, 2u);
			EXPECT_EQ(recovered.entries[0].status, CacheStatus::InProgress);
			EXPECT_EQ(recovered.entries[0].probingMode, ProbeTier::StatelessGplSpirv);
			EXPECT_EQ(recovered.entries[0].updatedAtEpochMs, 1744000001234LL);
		}
	}

	void TestPixelOracleAllFailureModesAndTolerance()
	{
		using namespace VulkanShaderProbe;

		// 1. Valid Rung 0 framebuffer passes.
		{
			const auto fb = BuildPassingRung0Framebuffer();
			const auto res = VerifyRung0ProbePixels(fb.data(), fb.size());
			EXPECT_TRUE(res.ok);
			EXPECT_EQ(res.failureReason, FallbackReason::None);
		}

		// 2. +-3 LSB passes, +-4 LSB fails.
		{
			auto fb = BuildPassingRung0Framebuffer();
			const size_t idx = (11u * 16u + 11u) * 4u;
			fb[idx + 0] = static_cast<uint8_t>(kQ3ExpectedBlendedRgba[0] + 3);
			fb[idx + 1] = static_cast<uint8_t>(kQ3ExpectedBlendedRgba[1] - 3);
			EXPECT_TRUE(VerifyRung0ProbePixels(fb.data(), fb.size()).ok);

			fb[idx + 0] = static_cast<uint8_t>(kQ3ExpectedBlendedRgba[0] + 4);
			const auto failRes = VerifyRung0ProbePixels(fb.data(), fb.size());
			EXPECT_FALSE(failRes.ok);
			EXPECT_EQ(failRes.failureReason, FallbackReason::Q3FoBlend);
		}

		// 3. Solid-color / blank screen bug (NVIDIA R570..R589 / Maxwell-Pascal symptom) -> q0_tex_uv_varyings.
		{
			std::array<uint8_t, kProbeReadbackBytes> solid{};
			FillRect(solid, 0, 0, 16, 16, kQuadRedRgba);
			const auto res = VerifyRung0ProbePixels(solid.data(), solid.size());
			EXPECT_FALSE(res.ok);
			EXPECT_EQ(res.failureReason, FallbackReason::Q0TexUvVaryings);
		}

		// 4. Zero-UV / collapsed NoPerspective varying bug (top==bottom or left==right) -> q0_tex_uv_varyings.
		{
			auto fb = BuildPassingRung0Framebuffer();
			FillRect(fb, 0, 4, 4, 8, kQuadRedRgba); // v varying stuck at 0
			const auto res = VerifyRung0ProbePixels(fb.data(), fb.size());
			EXPECT_FALSE(res.ok);
			EXPECT_EQ(res.failureReason, FallbackReason::Q0TexUvVaryings);
		}

		// 5. Q1 cull / depth / rasterizer-discard bug (Red overwrites Green at (11,3)) -> q1_eds_cull_depth.
		{
			auto fb = BuildPassingRung0Framebuffer();
			FillRect(fb, 8, 0, 16, 8, kQuadRedRgba);
			const auto res = VerifyRung0ProbePixels(fb.data(), fb.size());
			EXPECT_FALSE(res.ok);
			EXPECT_EQ(res.failureReason, FallbackReason::Q1EdsCullDepth);
		}

		// 6. Q2 OpKill broken or stencil EQUAL ignored ((2,11) painted Cyan instead of sentinel) -> q2_eds_topo_stencil_kill.
		{
			auto fb = BuildPassingRung0Framebuffer();
			FillRect(fb, 0, 8, 4, 16, kQ2CyanRgba);
			const auto res = VerifyRung0ProbePixels(fb.data(), fb.size());
			EXPECT_FALSE(res.ok);
			EXPECT_EQ(res.failureReason, FallbackReason::Q2EdsTopoStencilKill);
		}

		// 7. Q2 TRIANGLE_STRIP topology switch or stencil REPLACE broken ((5,11) stays sentinel) -> q2_eds_topo_stencil_kill.
		{
			auto fb = BuildPassingRung0Framebuffer();
			FillRect(fb, 4, 8, 8, 16, kSentinelRgba);
			const auto res = VerifyRung0ProbePixels(fb.data(), fb.size());
			EXPECT_FALSE(res.ok);
			EXPECT_EQ(res.failureReason, FallbackReason::Q2EdsTopoStencilKill);
		}

		// 8. Q3 FO blend-constants broken ((11,11) unblended src color) -> q3_fo_blend.
		{
			auto fb = BuildPassingRung0Framebuffer();
			FillRect(fb, 8, 8, 16, 16, kQ3SrcRgba);
			const auto res = VerifyRung0ProbePixels(fb.data(), fb.size());
			EXPECT_FALSE(res.ok);
			EXPECT_EQ(res.failureReason, FallbackReason::Q3FoBlend);
		}

		// 9. Rung 1 pixel oracle (with and without LTO quadrant).
		{
			const auto fbNoLto = BuildPassingRung1Framebuffer(false);
			EXPECT_TRUE(VerifyRung1ProbePixels(fbNoLto.data(), fbNoLto.size(), false).ok);
			const auto missLto = VerifyRung1ProbePixels(fbNoLto.data(), fbNoLto.size(), true);
			EXPECT_FALSE(missLto.ok);
			EXPECT_EQ(missLto.failureReason, FallbackReason::LegacyQ1LtoLink);

			const auto fbWithLto = BuildPassingRung1Framebuffer(true);
			EXPECT_TRUE(VerifyRung1ProbePixels(fbWithLto.data(), fbWithLto.size(), true).ok);
		}
	}

	void TestSidecarJsonContractAndFaultInjectionParser()
	{
		using namespace VulkanShaderProbe;

		GpuShaderFallbackSidecar sc{};
		sc.schemaVersion = kSidecarSchemaVersion;
		sc.probeSchemaVersion = kShaderProbeSchemaVersion;
		sc.updatedAtEpochMs = 1744000012345LL;
		sc.fallbackActive = true;
		sc.userOverride = false;
		sc.fingerprintKey = "10de:24a0:4:914e4000:404138:0:1";
		sc.gpuName = "NVIDIA GeForce \"RTX\" 3070 Ti";
		sc.driverVersion = "581.57";
		sc.requestedMode = "auto";
		sc.activeMode = "legacy_gpl";
		sc.probeResult = ProbeResult::DemotedLegacyGpl;
		sc.fallbackReason = FallbackReason::Q0TexUvVaryings;
		sc.probeTimeUs = 2840u;

		const std::string json = BuildGpuShaderFallbackSidecarJson(sc);
		picojson::value root;
		const std::string err = picojson::parse(root, json);
		EXPECT_TRUE(err.empty() && root.is<picojson::object>());
		const auto& o = root.get<picojson::object>();
		EXPECT_EQ(o.size(), size_t{ 13 });
		EXPECT_EQ(o.at("schemaVersion").get<double>(), 1.0);
		EXPECT_EQ(o.at("probeSchemaVersion").get<double>(), 2.0);
		EXPECT_EQ(o.at("updatedAtEpochMs").get<double>(), 1744000012345.0);
		EXPECT_EQ(o.at("fallbackActive").get<bool>(), true);
		EXPECT_EQ(o.at("userOverride").get<bool>(), false);
		EXPECT_EQ(o.at("fingerprintKey").get<std::string>(), sc.fingerprintKey);
		EXPECT_EQ(o.at("gpuName").get<std::string>(), sc.gpuName);
		EXPECT_EQ(o.at("driverVersion").get<std::string>(), std::string("581.57"));
		EXPECT_EQ(o.at("requestedMode").get<std::string>(), std::string("auto"));
		EXPECT_EQ(o.at("activeMode").get<std::string>(), std::string("legacy_gpl"));
		EXPECT_EQ(o.at("probeResult").get<std::string>(), std::string("demoted_legacy_gpl"));
		EXPECT_EQ(o.at("fallbackReason").get<std::string>(), std::string("q0_tex_uv_varyings"));
		EXPECT_EQ(o.at("probeTimeUs").get<double>(), 2840.0);

		// Fault injection spec parser
		EXPECT_FALSE(ParseFaultInjectionSpec(nullptr).Active());
		EXPECT_FALSE(ParseFaultInjectionSpec("   ").Active());
		{
			const auto s = ParseFaultInjectionSpec("q0_tex_uv_varyings");
			EXPECT_EQ(s.rung0Reason, FallbackReason::Q0TexUvVaryings);
			EXPECT_EQ(s.rung1Reason, FallbackReason::None);
		}
		{
			const auto s = ParseFaultInjectionSpec("legacy_q0_fast_link");
			EXPECT_EQ(s.rung0Reason, FallbackReason::InjectedFault);
			EXPECT_EQ(s.rung1Reason, FallbackReason::LegacyQ0FastLink);
		}
		{
			const auto s = ParseFaultInjectionSpec("device_lost,legacy_q1_lto_link");
			EXPECT_EQ(s.rung0Reason, FallbackReason::DeviceLost);
			EXPECT_EQ(s.rung1Reason, FallbackReason::LegacyQ1LtoLink);
			EXPECT_TRUE(ReasonRequiresDeviceRecreate(s.rung0Reason));
			EXPECT_FALSE(ReasonRequiresDeviceRecreate(s.rung1Reason));
		}
		{
			const auto s = ParseFaultInjectionSpec("all:fence_timeout");
			EXPECT_EQ(s.rung0Reason, FallbackReason::FenceTimeout);
			EXPECT_EQ(s.rung1Reason, FallbackReason::FenceTimeout);
			EXPECT_TRUE(ReasonRequiresDeviceRecreate(s.rung0Reason));
		}
		{
			const auto s = ParseFaultInjectionSpec("custom_unknown_reason");
			EXPECT_EQ(s.rung0Reason, FallbackReason::InjectedFault);
		}
		EXPECT_TRUE(IsForceProbeEnvEnabled("force"));
		EXPECT_TRUE(IsForceProbeEnvEnabled(" FORCE "));
		EXPECT_TRUE(IsForceProbeEnvEnabled("1"));
		EXPECT_FALSE(IsForceProbeEnvEnabled("auto"));
		EXPECT_FALSE(IsForceProbeEnvEnabled(nullptr));
	}

	void TestStrictMonotonicSafetyCeilingsAndRuntimeDeviceLostSelfDemotion()
	{
		using namespace VulkanShaderProbe;

		auto makeNvVer = [](uint32_t major, uint32_t minor) -> uint32_t {
			return (major << 22) | (minor << 14);
		};
		const auto fullCfg = BuildFullStatelessConfig();

		// 1. AMD Windows (0x1002, driverId=1 AMD_PROPRIETARY & driverId=2 AMD_OPEN_SOURCE)
		//    across 26.11.2, 26.2.2, 2.0.353, 26.12.1, 24.30.66 -> strictly Monolithic ceiling,
		//    probe NEVER runs Rung 0/1 (even with forceReprobe=true or poisoned cache), fallbackActive == false.
		for (VkDriverId amdDrv : { VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_AMD_OPEN_SOURCE })
		{
			for (uint32_t amdVer : {
				VK_MAKE_API_VERSION(0, 26, 11, 2),
				VK_MAKE_API_VERSION(0, 26, 2, 2),
				VK_MAKE_API_VERSION(0, 2, 0, 353),
				VK_MAKE_API_VERSION(0, 26, 12, 1),
				VK_MAKE_API_VERSION(0, 24, 30, 66) })
			{
				ProbeSafetyCeilingInput cin{};
				cin.driverId = amdDrv;
				cin.driverVersion = amdVer;
				cin.vendorId = 0x1002u;
				cin.deviceId = 0x744Cu;
				cin.hwCanStatelessGpl = true;
				cin.hwCanLegacyGpl = true;
				const ProbeTier ceiling = ComputeMaxAllowedProbeTier(cin);
				EXPECT_EQ(ceiling, ProbeTier::Monolithic);

				ProbeCacheEntry poisoned{};
				poisoned.fingerprintKey = "1002:744c:1:682c002:404000:0:2";
				poisoned.status = CacheStatus::Complete;
				poisoned.activeMode = ProbeTier::StatelessGplSpirv;
				poisoned.probeResult = ProbeResult::PassStatelessGplSpirv;

				PreDevicePolicyInput preIn{};
				preIn.resolvedConfig = fullCfg;
				preIn.hwCanStatelessGpl = true;
				preIn.hwCanLegacyGpl = true;
				preIn.maxAllowedTier = ceiling;
				preIn.cachedEntry = poisoned;
				preIn.forceReprobe = true;
				const auto dec = EvaluatePreDevicePolicy(preIn);
				EXPECT_FALSE(dec.runLiveProbe);
				EXPECT_EQ(dec.targetTier, ProbeTier::Monolithic);
				EXPECT_EQ(dec.maxAllowedTier, ProbeTier::Monolithic);
				EXPECT_FALSE(dec.fallbackActive);
				EXPECT_EQ(dec.fallbackReason, FallbackReason::None);
				EXPECT_EQ(dec.finalResult, ProbeResult::SkippedUnsupportedHw);
				EXPECT_TRUE(dec.commitCacheImmediately);
				EXPECT_TRUE(dec.writeSidecarImmediately);
			}
		}

		// 2. Intel Windows, Apple/MoltenVK, Wine (even on NVIDIA/RADV), broken Mesa RADV, unknown driverId=0
		//    -> strictly Monolithic ceiling, probe skipped, fallbackActive == false.
		{
			struct MonoCase { VkDriverId drv; uint32_t ver; bool wine; bool brokenRadv; };
			const std::array<MonoCase, 6> cases = {{
				{ VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, (101u << 14) | 6078u, false, false },
				{ VK_DRIVER_ID_MOLTENVK, VK_MAKE_API_VERSION(0, 1, 2, 11), false, false },
				{ VK_DRIVER_ID_NVIDIA_PROPRIETARY, makeNvVer(591, 86), true, false },
				{ VK_DRIVER_ID_MESA_RADV, VK_MAKE_API_VERSION(0, 26, 0, 5), true, false },
				{ VK_DRIVER_ID_MESA_RADV, VK_MAKE_API_VERSION(0, 26, 0, 4), false, true },
				{ static_cast<VkDriverId>(0), 0u, false, false },
			}};
			for (const auto& c : cases)
			{
				ProbeSafetyCeilingInput cin{};
				cin.driverId = c.drv;
				cin.driverVersion = c.ver;
				cin.runningUnderWine = c.wine;
				cin.hwCanStatelessGpl = true;
				cin.hwCanLegacyGpl = true;
				const ProbeTier ceiling = ComputeMaxAllowedProbeTier(cin);
				EXPECT_EQ(ceiling, ProbeTier::Monolithic);

				PreDevicePolicyInput preIn{};
				preIn.resolvedConfig = fullCfg;
				preIn.hwCanStatelessGpl = true;
				preIn.hwCanLegacyGpl = true;
				preIn.isBrokenMesaRadv = c.brokenRadv;
				preIn.maxAllowedTier = ceiling;
				const auto dec = EvaluatePreDevicePolicy(preIn);
				EXPECT_FALSE(dec.runLiveProbe);
				EXPECT_EQ(dec.targetTier, ProbeTier::Monolithic);
				EXPECT_FALSE(dec.fallbackActive);
			}
		}

		// 3. NVIDIA R580 (581.80, RTX 4080 #651) & R570 (572.70) -> strictly LegacyGpl ceiling,
		//    starts at Rung 1 ONLY, NEVER promotes to stateless_gpl_spirv, clean Rung 1 pass has
		//    fallbackActive == false, Rung 1 failure demotes to Monolithic with fallbackActive == true.
		for (uint32_t nvVer : { makeNvVer(581, 80), makeNvVer(572, 70), makeNvVer(570, 0), makeNvVer(589, 99) })
		{
			ProbeSafetyCeilingInput cin{};
			cin.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			cin.driverVersion = nvVer;
			cin.vendorId = 0x10DEu;
			cin.deviceId = 0x2704u; // RTX 4080
			cin.preTuringNvidia = false;
			cin.hwCanStatelessGpl = true;
			cin.hwCanLegacyGpl = true;
			const ProbeTier ceiling = ComputeMaxAllowedProbeTier(cin);
			EXPECT_EQ(ceiling, ProbeTier::LegacyGpl);

			// Cold boot starts at LegacyGpl (Rung 1), NEVER Rung 0!
			PreDevicePolicyInput coldIn{};
			coldIn.resolvedConfig = fullCfg;
			coldIn.hwCanStatelessGpl = true;
			coldIn.hwCanLegacyGpl = true;
			coldIn.maxAllowedTier = ceiling;
			const auto coldDec = EvaluatePreDevicePolicy(coldIn);
			EXPECT_TRUE(coldDec.runLiveProbe);
			EXPECT_EQ(coldDec.targetTier, ProbeTier::LegacyGpl);

			// Even forceReprobe starts at LegacyGpl, never Rung 0.
			auto forceIn = coldIn;
			forceIn.forceReprobe = true;
			const auto forceDec = EvaluatePreDevicePolicy(forceIn);
			EXPECT_TRUE(forceDec.runLiveProbe);
			EXPECT_EQ(forceDec.targetTier, ProbeTier::LegacyGpl);

			// Even a poisoned cache claiming stateless_gpl_spirv is clamped down to LegacyGpl.
			ProbeCacheEntry poisoned{};
			poisoned.fingerprintKey = "10de:2704:4:91540000:404138:0:2";
			poisoned.status = CacheStatus::Complete;
			poisoned.activeMode = ProbeTier::StatelessGplSpirv;
			poisoned.probeResult = ProbeResult::PassStatelessGplSpirv;
			auto warmIn = coldIn;
			warmIn.cachedEntry = poisoned;
			const auto warmDec = EvaluatePreDevicePolicy(warmIn);
			EXPECT_FALSE(warmDec.runLiveProbe);
			EXPECT_EQ(warmDec.targetTier, ProbeTier::LegacyGpl);

			// Clean Rung 1 pass on ceiling-capped R580 -> PassLegacyGpl + fallbackActive == false (no warning spam!).
			PostProbeStepInput passIn{};
			passIn.probedTier = ProbeTier::LegacyGpl;
			passIn.maxAllowedTier = ceiling;
			passIn.passed = true;
			passIn.hwCanStatelessGpl = true;
			passIn.hwCanLegacyGpl = true;
			const auto passDec = EvaluatePostProbeStep(passIn);
			EXPECT_TRUE(passDec.finished);
			EXPECT_EQ(passDec.nextTier, ProbeTier::LegacyGpl);
			EXPECT_EQ(passDec.finalResult, ProbeResult::PassLegacyGpl);
			EXPECT_FALSE(passDec.fallbackActive);
			EXPECT_EQ(passDec.finalFallbackReason, FallbackReason::None);

			// Rung 1 failure on R580 -> demotes to Monolithic + fallbackActive == true!
			PostProbeStepInput failIn = passIn;
			failIn.passed = false;
			failIn.stepFailureReason = FallbackReason::LegacyQ0FastLink;
			const auto failDec = EvaluatePostProbeStep(failIn);
			EXPECT_TRUE(failDec.finished);
			EXPECT_EQ(failDec.nextTier, ProbeTier::Monolithic);
			EXPECT_EQ(failDec.finalResult, ProbeResult::DemotedMonolithic);
			EXPECT_TRUE(failDec.fallbackActive);
			EXPECT_EQ(failDec.finalFallbackReason, FallbackReason::LegacyQ0FastLink);
		}

		// 4. Pre-Pascal NVIDIA (Kepler / Maxwell: GTX 750 Ti 0x1380, GTX 960 0x1401, GTX 980 Ti 0x17C8)
		//    -> strictly Monolithic ceiling (0 us probe skipped), including clamping any cached
		//    legacy_gpl or stateless_gpl_spirv entry straight to Monolithic without a schema bump.
		for (uint32_t maxwellDeviceId : { 0x1184u, 0x1380u, 0x1401u, 0x17C8u })
		{
			for (uint32_t nvVer : { makeNvVer(560, 94), makeNvVer(582, 78), makeNvVer(591, 86) })
			{
				ProbeSafetyCeilingInput cin{};
				cin.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
				cin.driverVersion = nvVer;
				cin.vendorId = 0x10DEu;
				cin.deviceId = maxwellDeviceId;
				cin.preTuringNvidia = true;
				cin.hwCanStatelessGpl = true;
				cin.hwCanLegacyGpl = true;
				const ProbeTier ceiling = ComputeMaxAllowedProbeTier(cin);
				EXPECT_EQ(ceiling, ProbeTier::Monolithic);

				// Cold boot skips live probe cleanly onto Monolithic (fallbackActive == false).
				PreDevicePolicyInput coldIn{};
				coldIn.resolvedConfig = fullCfg;
				coldIn.hwCanStatelessGpl = true;
				coldIn.hwCanLegacyGpl = true;
				coldIn.maxAllowedTier = ceiling;
				const auto coldDec = EvaluatePreDevicePolicy(coldIn);
				EXPECT_FALSE(coldDec.runLiveProbe);
				EXPECT_EQ(coldDec.targetTier, ProbeTier::Monolithic);
				EXPECT_EQ(coldDec.maxAllowedTier, ProbeTier::Monolithic);
				EXPECT_FALSE(coldDec.fallbackActive);
				EXPECT_EQ(coldDec.finalResult, ProbeResult::SkippedUnsupportedHw);
				EXPECT_TRUE(coldDec.commitCacheImmediately);
				EXPECT_TRUE(coldDec.writeSidecarImmediately);

				// Existing v2 cache claiming legacy_gpl (pre-fix Maxwell user) immediately clamps
				// to Monolithic and rewrites cache + sidecar without forcing a schema bump.
				ProbeCacheEntry cachedLegacy{};
				cachedLegacy.fingerprintKey = "10de:17c8:4:91938000:404138:0:2";
				cachedLegacy.status = CacheStatus::Complete;
				cachedLegacy.activeMode = ProbeTier::LegacyGpl;
				cachedLegacy.probeResult = ProbeResult::PassLegacyGpl;
				PreDevicePolicyInput warmIn = coldIn;
				warmIn.cachedEntry = cachedLegacy;
				const auto warmDec = EvaluatePreDevicePolicy(warmIn);
				EXPECT_FALSE(warmDec.runLiveProbe);
				EXPECT_EQ(warmDec.targetTier, ProbeTier::Monolithic);
				EXPECT_EQ(warmDec.maxAllowedTier, ProbeTier::Monolithic);
				EXPECT_FALSE(warmDec.fallbackActive);
				EXPECT_EQ(warmDec.finalResult, ProbeResult::SkippedUnsupportedHw);
				EXPECT_TRUE(warmDec.commitCacheImmediately);
				EXPECT_TRUE(warmDec.writeSidecarImmediately);
			}
		}

		// 4b. Consumer Pascal NVIDIA (GTX 1050 0x1C81, GTX 1060 0x1C03, GTX 1070 0x1B81,
		//     GTX 1080 Ti 0x1B06, plus Tesla GP100 0x15F8) on 560.94, 582.78, and 591.86
		//     -> strictly LegacyGpl ceiling (never promoted to stateless_gpl_spirv, never
		//     downgraded to Monolithic by the pre-Pascal gate).
		for (uint32_t pascalDeviceId : { 0x15F8u, 0x1B06u, 0x1B81u, 0x1C03u, 0x1C81u })
		{
			for (uint32_t nvVer : { makeNvVer(560, 94), makeNvVer(582, 78), makeNvVer(591, 86) })
			{
				ProbeSafetyCeilingInput cin{};
				cin.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
				cin.driverVersion = nvVer;
				cin.vendorId = 0x10DEu;
				cin.deviceId = pascalDeviceId;
				cin.preTuringNvidia = true;
				cin.hwCanStatelessGpl = true;
				cin.hwCanLegacyGpl = true;
				const ProbeTier ceiling = ComputeMaxAllowedProbeTier(cin);
				EXPECT_EQ(ceiling, ProbeTier::LegacyGpl);

				PreDevicePolicyInput preIn{};
				preIn.resolvedConfig = fullCfg;
				preIn.hwCanStatelessGpl = true;
				preIn.hwCanLegacyGpl = true;
				preIn.maxAllowedTier = ceiling;
				const auto preDec = EvaluatePreDevicePolicy(preIn);
				EXPECT_TRUE(preDec.runLiveProbe);
				EXPECT_EQ(preDec.targetTier, ProbeTier::LegacyGpl);

				// Crash breadcrumb during Rung 1 on Pascal recovers straight to Monolithic + fallbackActive == true.
				ProbeCacheEntry crashR1{};
				crashR1.fingerprintKey = "10de:1b81:4:93ee0000:404138:0:2";
				crashR1.status = CacheStatus::InProgress;
				crashR1.probingMode = ProbeTier::LegacyGpl;
				preIn.cachedEntry = crashR1;
				const auto crashDec = EvaluatePreDevicePolicy(preIn);
				EXPECT_FALSE(crashDec.runLiveProbe);
				EXPECT_EQ(crashDec.targetTier, ProbeTier::Monolithic);
				EXPECT_EQ(crashDec.finalResult, ProbeResult::CrashedRecoveredMonolithic);
				EXPECT_TRUE(crashDec.fallbackActive);
			}
		}

		// 5. Verified Turing+ NVIDIA (RTX 4080 0x2704, RTX 5080 0x2B85 on >= 590 & 560.94)
		//    & non-broken Linux Mesa RADV -> StatelessGplSpirv ceiling,
		//    runs Rung 0, passes stateless_gpl_spirv, demotes on fault OR runtime VK_ERROR_DEVICE_LOST!
		for (uint32_t rtxDeviceId : { 0x2704u, 0x2B85u })
		{
			for (uint32_t nvVer : { makeNvVer(560, 94), makeNvVer(591, 86) })
			{
				ProbeSafetyCeilingInput cin{};
				cin.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
				cin.driverVersion = nvVer;
				cin.vendorId = 0x10DEu;
				cin.deviceId = rtxDeviceId;
				cin.preTuringNvidia = false;
				cin.hwCanStatelessGpl = true;
				cin.hwCanLegacyGpl = true;
				EXPECT_EQ(ComputeMaxAllowedProbeTier(cin), ProbeTier::StatelessGplSpirv);
			}
		}
		for (bool isRadv : { false, true })
		{
			ProbeSafetyCeilingInput cin{};
			cin.driverId = isRadv ? VK_DRIVER_ID_MESA_RADV : VK_DRIVER_ID_NVIDIA_PROPRIETARY;
			cin.driverVersion = isRadv ? VK_MAKE_API_VERSION(0, 26, 0, 5) : makeNvVer(591, 86);
			cin.vendorId = isRadv ? 0x1002u : 0x10DEu;
			cin.deviceId = isRadv ? 0x744Cu : 0x2B85u;
			cin.preTuringNvidia = false;
			cin.hwCanStatelessGpl = true;
			cin.hwCanLegacyGpl = true;
			const ProbeTier ceiling = ComputeMaxAllowedProbeTier(cin);
			EXPECT_EQ(ceiling, ProbeTier::StatelessGplSpirv);

			PreDevicePolicyInput preIn{};
			preIn.resolvedConfig = fullCfg;
			preIn.hwCanStatelessGpl = true;
			preIn.hwCanLegacyGpl = true;
			preIn.maxAllowedTier = ceiling;
			const auto preDec = EvaluatePreDevicePolicy(preIn);
			EXPECT_TRUE(preDec.runLiveProbe);
			EXPECT_EQ(preDec.targetTier, ProbeTier::StatelessGplSpirv);

			// Runtime VK_ERROR_DEVICE_LOST while on StatelessGplSpirv -> self-demotes to LegacyGpl (v2 cache + sidecar).
			RuntimeDeviceLostDemotionInput dl0{};
			dl0.userOverride = false;
			dl0.activeTier = ProbeTier::StatelessGplSpirv;
			dl0.hwCanLegacyGpl = true;
			dl0.maxAllowedTier = ceiling;
			const auto dl0Dec = EvaluateRuntimeDeviceLostDemotion(dl0);
			EXPECT_TRUE(dl0Dec.shouldDemote);
			EXPECT_EQ(dl0Dec.nextTier, ProbeTier::LegacyGpl);
			EXPECT_EQ(dl0Dec.probeResult, ProbeResult::CrashedRecoveredLegacyGpl);
			EXPECT_EQ(dl0Dec.fallbackReason, FallbackReason::DeviceLost);
			EXPECT_TRUE(dl0Dec.fallbackActive);

			// Verify serialized v2 cache + sidecar round-trip heals next boot cleanly onto LegacyGpl!
			ProbeCache c{};
			UpsertCacheEntry(c, BuildRuntimeDeviceLostCacheEntry("10de:2b85:4:93ee0000:404138:0:2", ProbeTier::StatelessGplSpirv, dl0Dec, 1767291000000LL));
			const std::string cJson = SerializeProbeCacheJson(c);
			const ProbeCache reloaded = ParseProbeCacheJson(cJson);
			EXPECT_EQ(reloaded.schemaVersion, 2u);
			const auto* entry = reloaded.Find("10de:2b85:4:93ee0000:404138:0:2");
			EXPECT_TRUE(entry != nullptr);
			if (entry)
			{
				PreDevicePolicyInput nextBoot = preIn;
				nextBoot.cachedEntry = *entry;
				const auto nextDec = EvaluatePreDevicePolicy(nextBoot);
				EXPECT_FALSE(nextDec.runLiveProbe);
				EXPECT_EQ(nextDec.targetTier, ProbeTier::LegacyGpl);
				EXPECT_EQ(nextDec.finalResult, ProbeResult::CachedLegacyGpl);
				EXPECT_EQ(nextDec.fallbackReason, FallbackReason::DeviceLost);
				EXPECT_TRUE(nextDec.fallbackActive);
			}

			const auto sc = BuildRuntimeDeviceLostSidecar(
				"10de:2b85:4:93ee0000:404138:0:2", "NVIDIA RTX 5080", "591.86", "auto", dl0Dec, 1767291000000LL);
			EXPECT_EQ(sc.probeSchemaVersion, 2u);
			EXPECT_EQ(sc.activeMode, std::string("legacy_gpl"));
			EXPECT_EQ(sc.probeResult, ProbeResult::CrashedRecoveredLegacyGpl);
			EXPECT_EQ(sc.fallbackReason, FallbackReason::DeviceLost);
			EXPECT_TRUE(sc.fallbackActive);

			// Runtime VK_ERROR_DEVICE_LOST while on LegacyGpl -> self-demotes to Monolithic!
			RuntimeDeviceLostDemotionInput dl1 = dl0;
			dl1.activeTier = ProbeTier::LegacyGpl;
			const auto dl1Dec = EvaluateRuntimeDeviceLostDemotion(dl1);
			EXPECT_TRUE(dl1Dec.shouldDemote);
			EXPECT_EQ(dl1Dec.nextTier, ProbeTier::Monolithic);
			EXPECT_EQ(dl1Dec.probeResult, ProbeResult::CrashedRecoveredMonolithic);
			EXPECT_EQ(dl1Dec.fallbackReason, FallbackReason::DeviceLost);
			EXPECT_TRUE(dl1Dec.fallbackActive);

			// Runtime VK_ERROR_DEVICE_LOST while on Monolithic or userOverride -> no-op.
			RuntimeDeviceLostDemotionInput dlMono = dl0;
			dlMono.activeTier = ProbeTier::Monolithic;
			EXPECT_FALSE(EvaluateRuntimeDeviceLostDemotion(dlMono).shouldDemote);

			RuntimeDeviceLostDemotionInput dlOverride = dl0;
			dlOverride.userOverride = true;
			EXPECT_FALSE(EvaluateRuntimeDeviceLostDemotion(dlOverride).shouldDemote);
		}
	}
}

int main()
{
	TestFingerprintKeyExactFormatAndAllFieldInvalidation();
	TestAllMonotonicDagTransitionsAndCrashRecovery();
	TestLruCacheCapAndCorruptJsonRecovery();
	TestPixelOracleAllFailureModesAndTolerance();
	TestSidecarJsonContractAndFaultInjectionParser();
	TestStrictMonotonicSafetyCeilingsAndRuntimeDeviceLostSelfDemotion();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanShaderProbePolicyTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanShaderProbePolicyTest: ALL PASS\n");
	return 0;
}
