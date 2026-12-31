#pragma once

// Pure C++20 VK_EXT_graphics_pipeline_library (GPL) capability policy,
// 4-part pipeline library state keys/hashes, compatibility guards, and
// bounded O(1) LRU cache with reference-safe eviction.
//
// Intentionally free of Cemu runtime dependencies so standalone unit tests
// can include and verify every state key field, capability decision, and
// eviction/lifetime invariant directly.

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace VulkanGpl
{
	// Bounded in-memory cache caps for the 4 pipeline library subsets.
	inline constexpr size_t kDefaultMaxVertexInputLibs = 4096;
	inline constexpr size_t kDefaultMaxPreRastLibs = 8192;
	inline constexpr size_t kDefaultMaxFragShaderLibs = 8192;
	inline constexpr size_t kDefaultMaxFragOutputLibs = 4096;
	inline constexpr size_t kDefaultMaxPendingLtoJobs = 2048;

	enum class EnvToggle : uint8_t
	{
		Auto = 0,
		ForceOn = 1,
		ForceOff = 2,
	};

	inline std::string_view TrimAsciiWhitespace(std::string_view sv) noexcept
	{
		while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
			sv.remove_prefix(1);
		while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
			sv.remove_suffix(1);
		return sv;
	}

	inline bool EqualsAsciiCaseInsensitive(std::string_view a, std::string_view b) noexcept
	{
		if (a.size() != b.size())
			return false;
		for (size_t i = 0; i < a.size(); ++i)
		{
			if (std::tolower(static_cast<unsigned char>(a[i])) !=
				std::tolower(static_cast<unsigned char>(b[i])))
				return false;
		}
		return true;
	}

	// Parses CEMU_VK_GPL:
	// - unset / empty / "auto" -> EnvToggle::Auto
	// - "0" / "false" / "off" / "no" -> EnvToggle::ForceOff (forces legacy monolithic path)
	// - "1" / "true" / "on" / "yes" -> EnvToggle::ForceOn
	// - any unknown value falls back safely to EnvToggle::Auto.
	inline EnvToggle ParseEnvToggle(const char* rawValue) noexcept
	{
		if (rawValue == nullptr)
			return EnvToggle::Auto;
		const std::string_view trimmed = TrimAsciiWhitespace(std::string_view(rawValue));
		if (trimmed.empty() || EqualsAsciiCaseInsensitive(trimmed, "auto"))
			return EnvToggle::Auto;
		if (trimmed == "0" ||
			EqualsAsciiCaseInsensitive(trimmed, "false") ||
			EqualsAsciiCaseInsensitive(trimmed, "off") ||
			EqualsAsciiCaseInsensitive(trimmed, "no"))
			return EnvToggle::ForceOff;
		if (trimmed == "1" ||
			EqualsAsciiCaseInsensitive(trimmed, "true") ||
			EqualsAsciiCaseInsensitive(trimmed, "on") ||
			EqualsAsciiCaseInsensitive(trimmed, "yes"))
			return EnvToggle::ForceOn;
		return EnvToggle::Auto;
	}

	inline const char* EnvToggleToString(EnvToggle toggle) noexcept
	{
		switch (toggle)
		{
		case EnvToggle::Auto:
			return "auto";
		case EnvToggle::ForceOn:
			return "1";
		case EnvToggle::ForceOff:
			return "0";
		default:
			return "auto";
		}
	}

	struct CapabilityResult
	{
		bool enabled = false;
		bool fastLinking = false;
		bool independentInterpolationDecoration = false;
		bool driverAllowed = false;
		bool ltoEnabled = false;
		EnvToggle envToggle = EnvToggle::Auto;
		EnvToggle ltoEnvToggle = EnvToggle::Auto;
	};

	// Returns true for Mesa RADV driver versions inside the broken shader/pipeline
	// window [25.3.0, 26.0.4] (< 26.0.5), including 26.0.0-devel.
	inline constexpr bool IsBrokenMesaRadvVersion(uint32_t driverVersion) noexcept
	{
		if (driverVersion == 0u)
			return false;
		const uint32_t major = VK_API_VERSION_MAJOR(driverVersion);
		const uint32_t minor = VK_API_VERSION_MINOR(driverVersion);
		const uint32_t patch = VK_API_VERSION_PATCH(driverVersion);
		const bool atOrAbove25_3_0 = (major > 25u) || (major == 25u && minor >= 3u);
		const bool below26_0_5 = (major < 26u) || (major == 26u && minor == 0u && patch < 5u);
		return atOrAbove25_3_0 && below26_0_5;
	}

	// Allowlists Vulkan drivers verified safe for fast-linked GPL with
	// VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT under CEMU_VK_GPL=auto.
	// - Excludes Windows-under-Wine (wine_get_version detected), where winevulkan
	//   GPL independent-sets / background LTO translation regresses rendering.
	// - Excludes Mesa RADV 25.3.0..26.0.4 (< 26.0.5) broken pipeline window.
	// - AMD proprietary Windows drivers suffer immediate VK_ERROR_DEVICE_LOST on
	//   fast-linked sparse independent-set layouts, and Intel/AMDVLK drivers regress
	//   sync shader compile latency.
	// Explicit CEMU_VK_GPL=1 remains available for manual testing.
	inline bool IsDriverAllowedForAutoGpl(
		VkDriverId driverId,
		uint32_t driverVersion = 0u,
		bool runningUnderWine = false) noexcept
	{
		if (runningUnderWine)
			return false;
		if (driverId == VK_DRIVER_ID_NVIDIA_PROPRIETARY)
			return true;
		if (driverId == VK_DRIVER_ID_MESA_RADV)
			return !IsBrokenMesaRadvVersion(driverVersion);
		return false;
	}

	// Evaluates whether background/startup GPL link-time optimization (LTO) is active.
	// Default (unset / "auto") enables LTO whenever GPL is enabled; explicit
	// CEMU_VK_GPL_LTO=0/false/off/no isolates fast-link-only mode without disabling GPL.
	inline bool EvaluateLtoEnabled(bool gplEnabled, const char* ltoEnvValue) noexcept
	{
		if (!gplEnabled)
			return false;
		return ParseEnvToggle(ltoEnvValue) != EnvToggle::ForceOff;
	}

	// Evaluates whether VK_EXT_graphics_pipeline_library should be active.
	// Under auto, requires device extensions, graphicsPipelineLibrary feature,
	// fastLinking property, and an allowlisted driver (native NVIDIA proprietary or
	// Mesa RADV outside 25.3.0..26.0.4, never under Wine). CEMU_VK_GPL=0 always
	// forces legacy monolithic pipelines; CEMU_VK_GPL=1 bypasses the driver/Wine
	// allowlist if hardware supports fastLinking.
	inline CapabilityResult EvaluateCapability(
		bool extensionsSupported,
		bool graphicsPipelineLibraryFeature,
		bool fastLinkingProp,
		bool independentInterpolationDecorationProp,
		const char* envValue,
		VkDriverId driverId,
		const char* ltoEnvValue = nullptr,
		uint32_t driverVersion = 0u,
		bool runningUnderWine = false) noexcept
	{
		CapabilityResult res{};
		res.envToggle = ParseEnvToggle(envValue);
		res.ltoEnvToggle = ParseEnvToggle(ltoEnvValue);
		const bool hwGpl = extensionsSupported && graphicsPipelineLibraryFeature;
		res.fastLinking = hwGpl && fastLinkingProp;
		res.independentInterpolationDecoration = hwGpl && independentInterpolationDecorationProp;
		res.driverAllowed = IsDriverAllowedForAutoGpl(driverId, driverVersion, runningUnderWine);

		if (res.envToggle == EnvToggle::ForceOff)
		{
			res.enabled = false;
			res.ltoEnabled = false;
			return res;
		}
		if (res.envToggle == EnvToggle::ForceOn)
		{
			res.enabled = hwGpl && fastLinkingProp;
			res.ltoEnabled = EvaluateLtoEnabled(res.enabled, ltoEnvValue);
			return res;
		}
		res.enabled = hwGpl && fastLinkingProp && res.driverAllowed;
		res.ltoEnabled = EvaluateLtoEnabled(res.enabled, ltoEnvValue);
		return res;
	}

	// Validates required handles and library count before entering vkCreateGraphicsPipelines
	// for GPL linking (VUID-VkGraphicsPipelineCreateInfo-layout-06602 / 06603).
	inline bool ValidateLinkLibrariesInputs(
		uint32_t libCount,
		bool allLibsNonNull,
		VkPipelineLayout layout,
		VkRenderPass renderPass) noexcept
	{
		return libCount > 0u &&
			libCount <= 4u &&
			allLibsNonNull &&
			layout != VK_NULL_HANDLE &&
			renderPass != VK_NULL_HANDLE;
	}

	enum class CompletedLtoAction : uint8_t
	{
		None = 0,
		Submit = 1,
		DestroyImmediately = 2,
	};

	// Decides how to handle the VkPipeline returned from background LTO linking so
	// pipelines orphaned mid-link (or non-null handles from error paths) are destroyed
	// immediately instead of being queued onto a dying VKRObjectPipeline.
	inline CompletedLtoAction ClassifyCompletedLtoPipeline(
		VkResult vkResult,
		VkPipeline ltoPipeline,
		bool isOrphaned) noexcept
	{
		if (ltoPipeline == VK_NULL_HANDLE)
			return CompletedLtoAction::None;
		if (vkResult == VK_SUCCESS && !isOrphaned)
			return CompletedLtoAction::Submit;
		return CompletedLtoAction::DestroyImmediately;
	}

	// Classifies whether creating a shader-bearing GPL sub-library
	// (PreRasterization or FragmentShader) performed an actual shader compile.
	// - In-memory LRU hit: never compiles.
	// - Cache-control probe (failOnCompileRequired == true) that succeeded:
	//   by the Vulkan spec, the driver satisfied creation from its application
	//   or internal disk cache without compiling shaders.
	// - Forced creation (failOnCompileRequired == false): uses creation feedback
	//   when available (valid + APPLICATION_PIPELINE_CACHE_HIT_BIT -> cache hit);
	//   otherwise conservatively treats creation as a shader compile.
	inline bool ClassifySubLibraryCompiledShader(
		bool inMemoryCacheHit,
		bool failOnCompileRequired,
		bool pipelineFeedbackEnabled,
		VkPipelineCreationFeedbackFlagsEXT feedbackFlags) noexcept
	{
		if (inMemoryCacheHit || failOnCompileRequired)
			return false;
		if (pipelineFeedbackEnabled)
		{
			const bool valid = (feedbackFlags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT) != 0;
			const bool appCacheHit = valid &&
				((feedbackFlags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT) != 0);
			return !appCacheHit;
		}
		return true;
	}

	struct GplFastLinkAccounting
	{
		bool isCacheHit = false;
		bool countInCompileOverlay = false;
		uint64_t syncOverlayDurationNs = 0;
	};

	// Classifies a completed GPL fast-link (VK_EXT_graphics_pipeline_library with
	// graphicsPipelineLibraryFastLinking == VK_TRUE, without LTO).
	// Mesa RADV skips radv_graphics_pipeline_compile on fast-links (zero shader
	// compilation) and never sets APPLICATION_PIPELINE_CACHE_HIT_BIT on fast-links.
	// Only count a pipeline cache miss / compile stall when a shader-bearing
	// sub-library (PreRasterization or FragmentShader) actually compiled a shader.
	inline GplFastLinkAccounting ClassifyGplFastLinkOutcome(
		bool preRastCompiledShader,
		bool rasterizerDiscard,
		bool fragCompiledShader,
		uint64_t preRastCompileDurationNs,
		uint64_t fragCompileDurationNs,
		uint64_t fallbackElapsedUs) noexcept
	{
		GplFastLinkAccounting out{};
		const bool compiledAnyShader = preRastCompiledShader || (!rasterizerDiscard && fragCompiledShader);
		if (!compiledAnyShader)
		{
			out.isCacheHit = true;
			out.countInCompileOverlay = false;
			out.syncOverlayDurationNs = 0;
			return out;
		}
		out.isCacheHit = false;
		out.countInCompileOverlay = true;
		uint64_t driverNs = preRastCompiledShader ? preRastCompileDurationNs : 0ull;
		if (!rasterizerDiscard && fragCompiledShader)
			driverNs += fragCompileDurationNs;
		out.syncOverlayDurationNs = (driverNs > 0ull) ? driverNs : (fallbackElapsedUs * 1000ull);
		return out;
	}

	// Classifies a completed monolithic vkCreateGraphicsPipelines call.
	// When !forceCompile (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT
	// was set and vkCreateGraphicsPipelines returned VK_SUCCESS), the Vulkan spec
	// guarantees zero compilation occurred (hit either the application VkPipelineCache
	// or the driver's internal disk cache, such as Mesa's shader cache db where
	// APPLICATION_PIPELINE_CACHE_HIT_BIT is intentionally cleared).
	inline bool ClassifyMonolithicPipelineCacheHit(
		bool forceCompile,
		bool pipelineFeedbackEnabled,
		VkPipelineCreationFeedbackFlagsEXT feedbackFlags) noexcept
	{
		if (!forceCompile)
			return true;
		if (pipelineFeedbackEnabled)
		{
			const bool valid = (feedbackFlags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT) != 0;
			return valid &&
				((feedbackFlags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT) != 0);
		}
		return false;
	}

	enum class IneligibilityReason : uint8_t
	{
		Eligible = 0,
		GplDisabled = 1,
		MissingVertexShader = 2,
		RectEmulationGeometryShader = 3,
		GeometryShaderNeedsIndependentInterpolation = 4,
		MissingPixelShaderWithoutRasterizerDiscard = 5,
	};

	struct PipelineEligibilityInput
	{
		bool gplEnabled = false;
		bool independentInterpolationDecoration = false;
		bool hasVertexShader = false;
		bool hasPixelShader = false;
		bool hasGeometryShader = false;
		bool hasRectEmulationGS = false;
		bool rasterizerDiscardEnable = false;
	};

	inline IneligibilityReason CheckPipelineEligibility(const PipelineEligibilityInput& in) noexcept
	{
		if (!in.gplEnabled)
			return IneligibilityReason::GplDisabled;
		if (!in.hasVertexShader)
			return IneligibilityReason::MissingVertexShader;
		// Emulated rect geometry shaders are created per PipelineInfo with transient
		// module ownership; keep them on the monolithic path.
		if (in.hasRectEmulationGS)
			return IneligibilityReason::RectEmulationGeometryShader;
		// Geometry shader outputs omit flat/noperspective qualifiers while pixel
		// shader inputs may declare them, which requires independent interpolation
		// decorations when compiled as separate pipeline libraries.
		if (in.hasGeometryShader && !in.independentInterpolationDecoration)
			return IneligibilityReason::GeometryShaderNeedsIndependentInterpolation;
		// Depth-only draws with rasterization enabled and no pixel shader are rare
		// and hit driver edge cases on 0-stage fragment shader libraries.
		if (!in.hasPixelShader && !in.rasterizerDiscardEnable)
			return IneligibilityReason::MissingPixelShaderWithoutRasterizerDiscard;
		return IneligibilityReason::Eligible;
	}

	inline bool IsPipelineEligible(const PipelineEligibilityInput& in) noexcept
	{
		return CheckPipelineEligibility(in) == IneligibilityReason::Eligible;
	}

	inline uint32_t ExpectedLibraryCount(const PipelineEligibilityInput& in) noexcept
	{
		if (!IsPipelineEligible(in))
			return 0u;
		return in.rasterizerDiscardEnable ? 2u : 4u;
	}

	enum class PreRastDslSlotKind : uint8_t
	{
		NullHandle = 0,       // VK_NULL_HANDLE (independent set owned by FragmentShader)
		Vertex = 1,           // set 0: vertex shader DSL
		Pixel = 2,            // set 1: pixel shader DSL
		EmptyPlaceholder = 3, // set 1: non-null empty DSL (bindingCount == 0) matching InitDescriptorSetLayouts
		Geometry = 4,         // set 2: geometry shader DSL
	};

	struct PreRastLayoutPlan
	{
		uint32_t setLayoutCount = 0;
		std::array<PreRastDslSlotKind, 3> slots = {
			PreRastDslSlotKind::NullHandle,
			PreRastDslSlotKind::NullHandle,
			PreRastDslSlotKind::NullHandle
		};

		bool operator==(const PreRastLayoutPlan& rhs) const noexcept = default;
	};

	// Plans the descriptor set layout slots for the Pre-Rasterization library so
	// the union of linked library layouts always matches m_pipelineLayout
	// (VUID-VkGraphicsPipelineCreateInfo-flags-06730 & 06729).
	// When rasterizerDiscardEnable is true, no FragmentShader library is linked,
	// so PreRast must carry the exact same set slots as m_pipelineLayout:
	//   set 0 = VS
	//   set 1 = PS if hasPixelDsl, else non-null empty placeholder if hasGeometryDsl
	//   set 2 = GS if hasGeometryDsl
	inline PreRastLayoutPlan PlanPreRastPipelineLayout(
		bool rasterizerDiscardEnable,
		bool hasPixelDsl,
		bool hasGeometryDsl) noexcept
	{
		PreRastLayoutPlan plan{};
		plan.slots[0] = PreRastDslSlotKind::Vertex;
		plan.setLayoutCount = 1;

		if (rasterizerDiscardEnable)
		{
			if (hasPixelDsl)
			{
				plan.slots[1] = PreRastDslSlotKind::Pixel;
				plan.setLayoutCount = 2;
			}
			else if (hasGeometryDsl)
			{
				plan.slots[1] = PreRastDslSlotKind::EmptyPlaceholder;
				plan.setLayoutCount = 2;
			}

			if (hasGeometryDsl)
			{
				plan.slots[2] = PreRastDslSlotKind::Geometry;
				plan.setLayoutCount = 3;
			}
		}
		else if (hasGeometryDsl)
		{
			plan.slots[1] = PreRastDslSlotKind::NullHandle;
			plan.slots[2] = PreRastDslSlotKind::Geometry;
			plan.setLayoutCount = 3;
		}

		return plan;
	}

	struct DynamicStateList
	{
		std::array<VkDynamicState, 4> states{};
		uint32_t count = 0;

		bool Contains(VkDynamicState state) const noexcept
		{
			for (uint32_t i = 0; i < count; ++i)
			{
				if (states[i] == state)
					return true;
			}
			return false;
		}

		bool operator==(const DynamicStateList& rhs) const noexcept
		{
			if (count != rhs.count)
				return false;
			for (uint32_t i = 0; i < count; ++i)
			{
				if (states[i] != rhs.states[i])
					return false;
			}
			return true;
		}
	};

	// Dynamic states for each GPL subset.
	// VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT is declared on PreRast,
	// FragShader, AND FragOutput whenever enabled so:
	// - 2-library rasterizerDiscardEnable==VK_TRUE pipelines preserve dynamic feedback
	//   loop state on the command buffer (VUID-vkCmdDraw-None-08877 / vkCmdDrawIndexed-None-08877).
	// - Cross-vendor and VVL subset checks (Khronos Vulkan-Docs #2504) stay satisfied.
	inline DynamicStateList BuildPreRastDynamicStates(
		bool dynamicDepthBias,
		bool dynamicAttachmentFeedbackLoop) noexcept
	{
		DynamicStateList list{};
		list.states[list.count++] = VK_DYNAMIC_STATE_VIEWPORT;
		list.states[list.count++] = VK_DYNAMIC_STATE_SCISSOR;
		if (dynamicDepthBias)
			list.states[list.count++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
		if (dynamicAttachmentFeedbackLoop)
			list.states[list.count++] = VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT;
		return list;
	}

	inline DynamicStateList BuildFragShaderDynamicStates(
		bool dynamicAttachmentFeedbackLoop) noexcept
	{
		DynamicStateList list{};
		if (dynamicAttachmentFeedbackLoop)
			list.states[list.count++] = VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT;
		return list;
	}

	inline DynamicStateList BuildFragOutputDynamicStates(
		bool dynamicBlendConstants,
		bool dynamicAttachmentFeedbackLoop) noexcept
	{
		DynamicStateList list{};
		if (dynamicBlendConstants)
			list.states[list.count++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
		if (dynamicAttachmentFeedbackLoop)
			list.states[list.count++] = VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT;
		return list;
	}

	// Reference-safe shutdown barrier for concurrent pipeline library cache calls.
	// Uses seq_cst Dekker ordering between m_shuttingDown and m_activeCalls so:
	// - Active callers take zero mutex locks on the non-shutdown hot path.
	// - BeginShutdownAndWait() never returns while any in-flight call holds a Guard.
	class ActiveCallBarrier
	{
	public:
		class Guard
		{
		public:
			explicit Guard(ActiveCallBarrier* barrier) noexcept
				: m_barrier(barrier)
			{
				if (m_barrier)
					m_active = m_barrier->TryEnter();
			}

			Guard(const Guard&) = delete;
			Guard& operator=(const Guard&) = delete;

			~Guard()
			{
				if (m_active && m_barrier)
					m_barrier->Leave();
			}

			bool IsActive() const noexcept { return m_active; }

		private:
			ActiveCallBarrier* m_barrier = nullptr;
			bool m_active = false;
		};

		bool IsShuttingDown() const noexcept
		{
			return m_shuttingDown.load(std::memory_order_acquire);
		}

		uint32_t ActiveCount() const noexcept
		{
			return m_activeCalls.load(std::memory_order_acquire);
		}

		// Marks shutdown active and blocks until all in-flight Guards have unwound.
		// Returns true for the first caller that transitions active -> shutting down.
		template <typename SlowCallback>
		bool BeginShutdownAndWait(std::chrono::milliseconds slowWarnInterval, SlowCallback&& onSlowDrain)
		{
			const bool wasShuttingDown = m_shuttingDown.exchange(true, std::memory_order_seq_cst);
			std::unique_lock lock(m_mutex);
			bool notifiedSlow = false;
			while (m_activeCalls.load(std::memory_order_seq_cst) != 0)
			{
				if (!m_cv.wait_for(lock, slowWarnInterval, [this]() {
					return m_activeCalls.load(std::memory_order_seq_cst) == 0;
				}))
				{
					if (!notifiedSlow)
					{
						notifiedSlow = true;
						const uint32_t remaining = m_activeCalls.load(std::memory_order_acquire);
						lock.unlock();
						onSlowDrain(remaining);
						lock.lock();
					}
				}
			}
			return !wasShuttingDown;
		}

	private:
		bool TryEnter() noexcept
		{
			if (m_shuttingDown.load(std::memory_order_acquire))
				return false;
			m_activeCalls.fetch_add(1, std::memory_order_seq_cst);
			if (m_shuttingDown.load(std::memory_order_seq_cst))
			{
				Leave();
				return false;
			}
			return true;
		}

		void Leave() noexcept
		{
			if (m_activeCalls.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
				m_shuttingDown.load(std::memory_order_seq_cst))
			{
				std::lock_guard lock(m_mutex);
				m_cv.notify_all();
			}
		}

		std::atomic<bool> m_shuttingDown{ false };
		std::atomic<uint32_t> m_activeCalls{ 0 };
		std::mutex m_mutex;
		std::condition_variable m_cv;
	};

	// Deterministic 64-bit SplitMix-based hash combiner.
	class HashCombiner
	{
	public:
		explicit constexpr HashCombiner(uint64_t seed = 0x243f6a8885a308d3ULL) noexcept
			: m_state(seed)
		{}

		constexpr void AddU64(uint64_t v) noexcept
		{
			uint64_t z = v + 0x9e3779b97f4a7c15ULL;
			z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
			z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
			z ^= (z >> 31);
			m_state ^= z + 0x9e3779b97f4a7c15ULL + (m_state << 6) + (m_state >> 2);
		}

		constexpr void AddU32(uint32_t v) noexcept
		{
			AddU64(static_cast<uint64_t>(v));
		}

		constexpr void AddBool(bool v) noexcept
		{
			AddU64(v ? 1ULL : 0ULL);
		}

		constexpr uint64_t Finish() const noexcept
		{
			uint64_t z = m_state;
			z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
			z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
			return z ^ (z >> 31);
		}

	private:
		uint64_t m_state;
	};

	inline uint32_t FloatBits(float value) noexcept
	{
		return std::bit_cast<uint32_t>(value);
	}

	// Canonical render-pass compatibility key.
	// Two render passes in Cemu are Vulkan-compatible iff all attachment formats,
	// attachment count, and session feedback-loop mode match.
	struct RenderPassKey
	{
		std::array<VkFormat, 8> colorFormats = {
			VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED,
			VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED
		};
		VkFormat depthFormat = VK_FORMAT_UNDEFINED;
		uint32_t colorAttachmentCount = 8;
		bool useAttachmentFeedbackLoop = false;

		bool operator==(const RenderPassKey& rhs) const noexcept = default;

		uint64_t HashValue() const noexcept
		{
			HashCombiner h(0x13198a2e03707344ULL);
			for (VkFormat fmt : colorFormats)
				h.AddU32(static_cast<uint32_t>(fmt));
			h.AddU32(static_cast<uint32_t>(depthFormat));
			h.AddU32(colorAttachmentCount);
			h.AddBool(useAttachmentFeedbackLoop);
			return h.Finish();
		}

		struct Hash
		{
			size_t operator()(const RenderPassKey& k) const noexcept
			{
				return static_cast<size_t>(k.HashValue());
			}
		};
	};

	struct DescriptorBindingKey
	{
		uint32_t binding = 0;
		VkDescriptorType descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
		uint32_t descriptorCount = 0;
		VkShaderStageFlags stageFlags = 0;

		bool operator==(const DescriptorBindingKey& rhs) const noexcept = default;
	};

	struct DescriptorSetLayoutKey
	{
		std::vector<DescriptorBindingKey> bindings;

		bool operator==(const DescriptorSetLayoutKey& rhs) const noexcept = default;

		uint64_t HashValue() const noexcept
		{
			HashCombiner h(0xa4093822299f31d0ULL);
			h.AddU64(bindings.size());
			for (const auto& b : bindings)
			{
				h.AddU32(b.binding);
				h.AddU32(static_cast<uint32_t>(b.descriptorType));
				h.AddU32(b.descriptorCount);
				h.AddU32(static_cast<uint32_t>(b.stageFlags));
			}
			return h.Finish();
		}

		struct Hash
		{
			size_t operator()(const DescriptorSetLayoutKey& k) const noexcept
			{
				return static_cast<size_t>(k.HashValue());
			}
		};
	};

	struct PipelineLayoutKey
	{
		VkPipelineLayoutCreateFlags flags = 0;
		uint32_t setLayoutCount = 0;
		std::array<uint64_t, 3> setLayoutIds = { 0, 0, 0 };

		bool operator==(const PipelineLayoutKey& rhs) const noexcept = default;

		uint64_t HashValue() const noexcept
		{
			HashCombiner h(0x082efa98ec4e6c89ULL);
			h.AddU32(static_cast<uint32_t>(flags));
			h.AddU32(setLayoutCount);
			for (uint64_t id : setLayoutIds)
				h.AddU64(id);
			return h.Finish();
		}

		struct Hash
		{
			size_t operator()(const PipelineLayoutKey& k) const noexcept
			{
				return static_cast<size_t>(k.HashValue());
			}
		};
	};

	// =========================================================================
	// Part 1: Vertex Input Interface Library Key
	// (VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT)
	// =========================================================================
	struct VertexInputKey
	{
		struct BindingDesc
		{
			uint32_t binding = 0;
			uint32_t stride = 0;
			VkVertexInputRate inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

			bool operator==(const BindingDesc& rhs) const noexcept = default;
		};

		struct AttributeDesc
		{
			uint32_t location = 0;
			uint32_t binding = 0;
			VkFormat format = VK_FORMAT_UNDEFINED;
			uint32_t offset = 0;

			bool operator==(const AttributeDesc& rhs) const noexcept = default;
		};

		struct DivisorDesc
		{
			uint32_t binding = 0;
			uint32_t divisor = 1;

			bool operator==(const DivisorDesc& rhs) const noexcept = default;
		};

		VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		VkBool32 primitiveRestartEnable = VK_FALSE;
		std::vector<BindingDesc> bindings;
		std::vector<AttributeDesc> attributes;
		std::vector<DivisorDesc> divisors;

		bool operator==(const VertexInputKey& rhs) const noexcept = default;

		static VertexInputKey FromVulkan(
			const VkPipelineVertexInputStateCreateInfo& vi,
			const VkPipelineInputAssemblyStateCreateInfo& ia,
			const VkPipelineVertexInputDivisorStateCreateInfoKHR* divisorState = nullptr)
		{
			VertexInputKey key{};
			key.topology = ia.topology;
			key.primitiveRestartEnable = ia.primitiveRestartEnable ? VK_TRUE : VK_FALSE;

			key.bindings.reserve(vi.vertexBindingDescriptionCount);
			for (uint32_t i = 0; i < vi.vertexBindingDescriptionCount; ++i)
			{
				const auto& b = vi.pVertexBindingDescriptions[i];
				key.bindings.push_back({ b.binding, b.stride, b.inputRate });
			}

			key.attributes.reserve(vi.vertexAttributeDescriptionCount);
			for (uint32_t i = 0; i < vi.vertexAttributeDescriptionCount; ++i)
			{
				const auto& a = vi.pVertexAttributeDescriptions[i];
				key.attributes.push_back({ a.location, a.binding, a.format, a.offset });
			}

			if (divisorState && divisorState->vertexBindingDivisorCount > 0 && divisorState->pVertexBindingDivisors)
			{
				key.divisors.reserve(divisorState->vertexBindingDivisorCount);
				for (uint32_t i = 0; i < divisorState->vertexBindingDivisorCount; ++i)
				{
					const auto& d = divisorState->pVertexBindingDivisors[i];
					key.divisors.push_back({ d.binding, d.divisor });
				}
			}

			return key;
		}

		uint64_t HashValue() const noexcept
		{
			HashCombiner h(0x452821e638d01377ULL);
			h.AddU32(static_cast<uint32_t>(topology));
			h.AddU32(static_cast<uint32_t>(primitiveRestartEnable));
			h.AddU64(bindings.size());
			for (const auto& b : bindings)
			{
				h.AddU32(b.binding);
				h.AddU32(b.stride);
				h.AddU32(static_cast<uint32_t>(b.inputRate));
			}
			h.AddU64(attributes.size());
			for (const auto& a : attributes)
			{
				h.AddU32(a.location);
				h.AddU32(a.binding);
				h.AddU32(static_cast<uint32_t>(a.format));
				h.AddU32(a.offset);
			}
			h.AddU64(divisors.size());
			for (const auto& d : divisors)
			{
				h.AddU32(d.binding);
				h.AddU32(d.divisor);
			}
			return h.Finish();
		}

		struct Hash
		{
			size_t operator()(const VertexInputKey& k) const noexcept
			{
				return static_cast<size_t>(k.HashValue());
			}
		};
	};

	// =========================================================================
	// Part 2: Pre-Rasterization Shaders Library Key
	// (VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT)
	// =========================================================================
	struct PreRasterizationKey
	{
		uint64_t vertexShaderId = 0;
		uint64_t geometryShaderId = 0;
		uint64_t pipelineLayoutId = 0;
		RenderPassKey renderPass{};
		uint32_t subpass = 0;

		uint32_t viewportCount = 1;
		uint32_t scissorCount = 1;

		VkBool32 depthClampEnable = VK_FALSE;
		VkBool32 rasterizerDiscardEnable = VK_FALSE;
		VkPolygonMode polygonMode = VK_POLYGON_MODE_FILL;
		VkCullModeFlags cullMode = VK_CULL_MODE_NONE;
		VkFrontFace frontFace = VK_FRONT_FACE_CLOCKWISE;
		VkBool32 depthBiasEnable = VK_FALSE;
		uint32_t depthBiasConstantFactorBits = 0;
		uint32_t depthBiasClampBits = 0;
		uint32_t depthBiasSlopeFactorBits = 0;
		uint32_t lineWidthBits = 0;

		bool hasDepthClipExt = false;
		VkBool32 depthClipEnable = VK_FALSE;
		bool dynamicDepthBias = false;
		bool dynamicAttachmentFeedbackLoop = false;
		bool robustBufferAccess = false;

		bool operator==(const PreRasterizationKey& rhs) const noexcept = default;

		static PreRasterizationKey FromVulkan(
			uint64_t vsShaderId,
			uint64_t gsShaderId,
			uint64_t preRastLayoutId,
			const RenderPassKey& rpKey,
			uint32_t subpassIndex,
			const VkPipelineViewportStateCreateInfo& viewport,
			const VkPipelineRasterizationStateCreateInfo& rast,
			const VkPipelineRasterizationDepthClipStateCreateInfoEXT* depthClipExt,
			bool hasDynamicDepthBias,
			bool hasDynamicAttachmentFeedbackLoop,
			bool useRobustBufferAccess) noexcept
		{
			PreRasterizationKey key{};
			key.vertexShaderId = vsShaderId;
			key.geometryShaderId = gsShaderId;
			key.pipelineLayoutId = preRastLayoutId;
			key.renderPass = rpKey;
			key.subpass = subpassIndex;

			key.viewportCount = viewport.viewportCount;
			key.scissorCount = viewport.scissorCount;

			key.depthClampEnable = rast.depthClampEnable ? VK_TRUE : VK_FALSE;
			key.rasterizerDiscardEnable = rast.rasterizerDiscardEnable ? VK_TRUE : VK_FALSE;
			key.polygonMode = rast.polygonMode;
			key.cullMode = rast.cullMode;
			key.frontFace = rast.frontFace;
			key.depthBiasEnable = rast.depthBiasEnable ? VK_TRUE : VK_FALSE;
			key.depthBiasConstantFactorBits = FloatBits(rast.depthBiasConstantFactor);
			key.depthBiasClampBits = FloatBits(rast.depthBiasClamp);
			key.depthBiasSlopeFactorBits = FloatBits(rast.depthBiasSlopeFactor);
			key.lineWidthBits = FloatBits(rast.lineWidth);

			if (depthClipExt != nullptr)
			{
				key.hasDepthClipExt = true;
				key.depthClipEnable = depthClipExt->depthClipEnable ? VK_TRUE : VK_FALSE;
			}
			key.dynamicDepthBias = hasDynamicDepthBias;
			key.dynamicAttachmentFeedbackLoop = hasDynamicAttachmentFeedbackLoop;
			key.robustBufferAccess = useRobustBufferAccess;
			return key;
		}

		uint64_t HashValue() const noexcept
		{
			HashCombiner h(0xbe5466cf34e90c6cULL);
			h.AddU64(vertexShaderId);
			h.AddU64(geometryShaderId);
			h.AddU64(pipelineLayoutId);
			h.AddU64(renderPass.HashValue());
			h.AddU32(subpass);
			h.AddU32(viewportCount);
			h.AddU32(scissorCount);
			h.AddU32(static_cast<uint32_t>(depthClampEnable));
			h.AddU32(static_cast<uint32_t>(rasterizerDiscardEnable));
			h.AddU32(static_cast<uint32_t>(polygonMode));
			h.AddU32(static_cast<uint32_t>(cullMode));
			h.AddU32(static_cast<uint32_t>(frontFace));
			h.AddU32(static_cast<uint32_t>(depthBiasEnable));
			h.AddU32(depthBiasConstantFactorBits);
			h.AddU32(depthBiasClampBits);
			h.AddU32(depthBiasSlopeFactorBits);
			h.AddU32(lineWidthBits);
			h.AddBool(hasDepthClipExt);
			h.AddU32(static_cast<uint32_t>(depthClipEnable));
			h.AddBool(dynamicDepthBias);
			h.AddBool(dynamicAttachmentFeedbackLoop);
			h.AddBool(robustBufferAccess);
			return h.Finish();
		}

		struct Hash
		{
			size_t operator()(const PreRasterizationKey& k) const noexcept
			{
				return static_cast<size_t>(k.HashValue());
			}
		};
	};

	// =========================================================================
	// Part 3: Fragment Shader Library Key
	// (VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)
	// =========================================================================
	struct FragmentShaderKey
	{
		struct StencilOpState
		{
			VkStencilOp failOp = VK_STENCIL_OP_KEEP;
			VkStencilOp passOp = VK_STENCIL_OP_KEEP;
			VkStencilOp depthFailOp = VK_STENCIL_OP_KEEP;
			VkCompareOp compareOp = VK_COMPARE_OP_NEVER;
			uint32_t compareMask = 0;
			uint32_t writeMask = 0;
			uint32_t reference = 0;

			bool operator==(const StencilOpState& rhs) const noexcept = default;
		};

		uint64_t pixelShaderId = 0;
		uint64_t pipelineLayoutId = 0;
		RenderPassKey renderPass{};
		uint32_t subpass = 0;

		VkBool32 depthTestEnable = VK_FALSE;
		VkBool32 depthWriteEnable = VK_FALSE;
		VkCompareOp depthCompareOp = VK_COMPARE_OP_NEVER;
		VkBool32 depthBoundsTestEnable = VK_FALSE;
		VkBool32 stencilTestEnable = VK_FALSE;
		uint32_t minDepthBoundsBits = 0;
		uint32_t maxDepthBoundsBits = 0;
		StencilOpState front{};
		StencilOpState back{};

		VkSampleCountFlagBits rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		VkBool32 sampleShadingEnable = VK_FALSE;
		uint32_t minSampleShadingBits = 0;
		VkBool32 alphaToCoverageEnable = VK_FALSE;
		VkBool32 alphaToOneEnable = VK_FALSE;

		bool dynamicAttachmentFeedbackLoop = false;
		bool robustBufferAccess = false;

		bool operator==(const FragmentShaderKey& rhs) const noexcept = default;

		static FragmentShaderKey FromVulkan(
			uint64_t psShaderId,
			uint64_t fragLayoutId,
			const RenderPassKey& rpKey,
			uint32_t subpassIndex,
			const VkPipelineDepthStencilStateCreateInfo& ds,
			const VkPipelineMultisampleStateCreateInfo& ms,
			bool hasDynamicAttachmentFeedbackLoop,
			bool useRobustBufferAccess) noexcept
		{
			FragmentShaderKey key{};
			key.pixelShaderId = psShaderId;
			key.pipelineLayoutId = fragLayoutId;
			key.renderPass = rpKey;
			key.subpass = subpassIndex;

			key.depthTestEnable = ds.depthTestEnable ? VK_TRUE : VK_FALSE;
			key.depthWriteEnable = ds.depthWriteEnable ? VK_TRUE : VK_FALSE;
			key.depthCompareOp = ds.depthCompareOp;
			key.depthBoundsTestEnable = ds.depthBoundsTestEnable ? VK_TRUE : VK_FALSE;
			key.stencilTestEnable = ds.stencilTestEnable ? VK_TRUE : VK_FALSE;
			key.minDepthBoundsBits = FloatBits(ds.minDepthBounds);
			key.maxDepthBoundsBits = FloatBits(ds.maxDepthBounds);

			auto copyStencil = [](const VkStencilOpState& src) noexcept -> StencilOpState {
				return {
					src.failOp,
					src.passOp,
					src.depthFailOp,
					src.compareOp,
					src.compareMask,
					src.writeMask,
					src.reference
				};
			};
			key.front = copyStencil(ds.front);
			key.back = copyStencil(ds.back);

			key.rasterizationSamples = ms.rasterizationSamples;
			key.sampleShadingEnable = ms.sampleShadingEnable ? VK_TRUE : VK_FALSE;
			key.minSampleShadingBits = FloatBits(ms.minSampleShading);
			key.alphaToCoverageEnable = ms.alphaToCoverageEnable ? VK_TRUE : VK_FALSE;
			key.alphaToOneEnable = ms.alphaToOneEnable ? VK_TRUE : VK_FALSE;

			key.dynamicAttachmentFeedbackLoop = hasDynamicAttachmentFeedbackLoop;
			key.robustBufferAccess = useRobustBufferAccess;
			return key;
		}

		uint64_t HashValue() const noexcept
		{
			HashCombiner h(0xc0ac29b7c97c50ddULL);
			h.AddU64(pixelShaderId);
			h.AddU64(pipelineLayoutId);
			h.AddU64(renderPass.HashValue());
			h.AddU32(subpass);
			h.AddU32(static_cast<uint32_t>(depthTestEnable));
			h.AddU32(static_cast<uint32_t>(depthWriteEnable));
			h.AddU32(static_cast<uint32_t>(depthCompareOp));
			h.AddU32(static_cast<uint32_t>(depthBoundsTestEnable));
			h.AddU32(static_cast<uint32_t>(stencilTestEnable));
			h.AddU32(minDepthBoundsBits);
			h.AddU32(maxDepthBoundsBits);

			auto hashStencil = [&h](const StencilOpState& s) noexcept {
				h.AddU32(static_cast<uint32_t>(s.failOp));
				h.AddU32(static_cast<uint32_t>(s.passOp));
				h.AddU32(static_cast<uint32_t>(s.depthFailOp));
				h.AddU32(static_cast<uint32_t>(s.compareOp));
				h.AddU32(s.compareMask);
				h.AddU32(s.writeMask);
				h.AddU32(s.reference);
			};
			hashStencil(front);
			hashStencil(back);

			h.AddU32(static_cast<uint32_t>(rasterizationSamples));
			h.AddU32(static_cast<uint32_t>(sampleShadingEnable));
			h.AddU32(minSampleShadingBits);
			h.AddU32(static_cast<uint32_t>(alphaToCoverageEnable));
			h.AddU32(static_cast<uint32_t>(alphaToOneEnable));
			h.AddBool(dynamicAttachmentFeedbackLoop);
			h.AddBool(robustBufferAccess);
			return h.Finish();
		}

		struct Hash
		{
			size_t operator()(const FragmentShaderKey& k) const noexcept
			{
				return static_cast<size_t>(k.HashValue());
			}
		};
	};

	// =========================================================================
	// Part 4: Fragment Output Interface Library Key
	// (VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)
	// =========================================================================
	struct FragmentOutputKey
	{
		struct BlendAttachment
		{
			VkBool32 blendEnable = VK_FALSE;
			VkBlendFactor srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
			VkBlendFactor dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
			VkBlendOp colorBlendOp = VK_BLEND_OP_ADD;
			VkBlendFactor srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
			VkBlendFactor dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
			VkBlendOp alphaBlendOp = VK_BLEND_OP_ADD;
			VkColorComponentFlags colorWriteMask = 0;

			bool operator==(const BlendAttachment& rhs) const noexcept = default;
		};

		RenderPassKey renderPass{};
		uint32_t subpass = 0;

		VkBool32 logicOpEnable = VK_FALSE;
		VkLogicOp logicOp = VK_LOGIC_OP_COPY;
		uint32_t attachmentCount = 0;
		std::array<BlendAttachment, 8> attachments{};
		std::array<uint32_t, 4> blendConstantsBits = { 0, 0, 0, 0 };

		VkSampleCountFlagBits rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		VkBool32 sampleShadingEnable = VK_FALSE;
		uint32_t minSampleShadingBits = 0;
		VkBool32 alphaToCoverageEnable = VK_FALSE;
		VkBool32 alphaToOneEnable = VK_FALSE;

		bool dynamicBlendConstants = false;
		bool dynamicAttachmentFeedbackLoop = false;

		bool operator==(const FragmentOutputKey& rhs) const noexcept = default;

		static FragmentOutputKey FromVulkan(
			const RenderPassKey& rpKey,
			uint32_t subpassIndex,
			const VkPipelineColorBlendStateCreateInfo& cb,
			const VkPipelineMultisampleStateCreateInfo& ms,
			bool hasDynamicBlendConstants,
			bool hasDynamicAttachmentFeedbackLoop) noexcept
		{
			FragmentOutputKey key{};
			key.renderPass = rpKey;
			key.subpass = subpassIndex;

			key.logicOpEnable = cb.logicOpEnable ? VK_TRUE : VK_FALSE;
			key.logicOp = cb.logicOp;
			key.attachmentCount = std::min<uint32_t>(cb.attachmentCount, 8u);
			if (cb.pAttachments != nullptr)
			{
				for (uint32_t i = 0; i < key.attachmentCount; ++i)
				{
					const auto& a = cb.pAttachments[i];
					key.attachments[i] = {
						a.blendEnable ? VK_TRUE : VK_FALSE,
						a.srcColorBlendFactor,
						a.dstColorBlendFactor,
						a.colorBlendOp,
						a.srcAlphaBlendFactor,
						a.dstAlphaBlendFactor,
						a.alphaBlendOp,
						a.colorWriteMask
					};
				}
			}
			for (size_t i = 0; i < 4; ++i)
				key.blendConstantsBits[i] = FloatBits(cb.blendConstants[i]);

			key.rasterizationSamples = ms.rasterizationSamples;
			key.sampleShadingEnable = ms.sampleShadingEnable ? VK_TRUE : VK_FALSE;
			key.minSampleShadingBits = FloatBits(ms.minSampleShading);
			key.alphaToCoverageEnable = ms.alphaToCoverageEnable ? VK_TRUE : VK_FALSE;
			key.alphaToOneEnable = ms.alphaToOneEnable ? VK_TRUE : VK_FALSE;

			key.dynamicBlendConstants = hasDynamicBlendConstants;
			key.dynamicAttachmentFeedbackLoop = hasDynamicAttachmentFeedbackLoop;
			return key;
		}

		uint64_t HashValue() const noexcept
		{
			HashCombiner h(0x3f84d5b5b5470917ULL);
			h.AddU64(renderPass.HashValue());
			h.AddU32(subpass);
			h.AddU32(static_cast<uint32_t>(logicOpEnable));
			h.AddU32(static_cast<uint32_t>(logicOp));
			h.AddU32(attachmentCount);
			for (uint32_t i = 0; i < attachmentCount && i < 8u; ++i)
			{
				const auto& a = attachments[i];
				h.AddU32(static_cast<uint32_t>(a.blendEnable));
				h.AddU32(static_cast<uint32_t>(a.srcColorBlendFactor));
				h.AddU32(static_cast<uint32_t>(a.dstColorBlendFactor));
				h.AddU32(static_cast<uint32_t>(a.colorBlendOp));
				h.AddU32(static_cast<uint32_t>(a.srcAlphaBlendFactor));
				h.AddU32(static_cast<uint32_t>(a.dstAlphaBlendFactor));
				h.AddU32(static_cast<uint32_t>(a.alphaBlendOp));
				h.AddU32(static_cast<uint32_t>(a.colorWriteMask));
			}
			for (uint32_t bits : blendConstantsBits)
				h.AddU32(bits);
			h.AddU32(static_cast<uint32_t>(rasterizationSamples));
			h.AddU32(static_cast<uint32_t>(sampleShadingEnable));
			h.AddU32(minSampleShadingBits);
			h.AddU32(static_cast<uint32_t>(alphaToCoverageEnable));
			h.AddU32(static_cast<uint32_t>(alphaToOneEnable));
			h.AddBool(dynamicBlendConstants);
			h.AddBool(dynamicAttachmentFeedbackLoop);
			return h.Finish();
		}

		struct Hash
		{
			size_t operator()(const FragmentOutputKey& k) const noexcept
			{
				return static_cast<size_t>(k.HashValue());
			}
		};
	};

	// =========================================================================
	// Bounded O(1) LRU Cache
	// Returns evicted values to caller so destructors (e.g. vkDestroyPipeline)
	// can execute safely outside mutex locks and after all shared_ptr refs drop.
	// =========================================================================
	template <typename Key, typename Value, typename KeyHash = typename Key::Hash>
	class BoundedLruCache
	{
	public:
		struct InsertResult
		{
			Value stored{};
			std::vector<Value> evicted{};
			bool inserted = false;
		};

		explicit BoundedLruCache(size_t maxEntries)
			: m_maxEntries(std::max<size_t>(1, maxEntries))
		{}

		std::optional<Value> Find(const Key& key)
		{
			auto it = m_index.find(key);
			if (it == m_index.end())
				return std::nullopt;
			m_lru.splice(m_lru.begin(), m_lru, it->second);
			return it->second->second;
		}

		InsertResult GetOrInsert(const Key& key, Value candidate)
		{
			InsertResult res{};
			auto it = m_index.find(key);
			if (it != m_index.end())
			{
				m_lru.splice(m_lru.begin(), m_lru, it->second);
				res.stored = it->second->second;
				res.inserted = false;
				return res;
			}

			m_lru.emplace_front(key, std::move(candidate));
			m_index.emplace(m_lru.front().first, m_lru.begin());
			res.stored = m_lru.front().second;
			res.inserted = true;

			while (m_lru.size() > m_maxEntries)
			{
				auto tail = std::prev(m_lru.end());
				m_index.erase(tail->first);
				res.evicted.emplace_back(std::move(tail->second));
				m_lru.pop_back();
				++m_evictions;
			}
			return res;
		}

		std::vector<Value> Clear()
		{
			std::vector<Value> drained;
			drained.reserve(m_lru.size());
			for (auto& entry : m_lru)
				drained.emplace_back(std::move(entry.second));
			m_index.clear();
			m_lru.clear();
			return drained;
		}

		size_t Size() const noexcept { return m_lru.size(); }
		size_t Capacity() const noexcept { return m_maxEntries; }
		uint64_t EvictionCount() const noexcept { return m_evictions; }

	private:
		using ListType = std::list<std::pair<Key, Value>>;
		size_t m_maxEntries;
		ListType m_lru;
		std::unordered_map<Key, typename ListType::iterator, KeyHash> m_index;
		uint64_t m_evictions = 0;
	};
} // namespace VulkanGpl
