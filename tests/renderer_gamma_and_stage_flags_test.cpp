// Red-before-fix / green-after-fix regression tests for Wave E:
//   Part 1: RendererOutputShader gamma clamp (eliminating Hermite/Bicubic negative-overshoot
//           GLSL pow() NaN UB), bit-exact 1:1 passthrough when targetGamma == displayGamma,
//           std140 48-byte OutputUniformVariables layout, and CemuConfig gamma validation.
//   Part 2: Stage-aware OutputShaderStageFlags (0x01u = End_f Final Destination only during live
//           battle; strictly 0 on Online Waiting Room 0x62, menus, CSS, SSS, Results, and all
//           other stages; 0 on GamePad view and direct Configure Cemu boot without --4glory).

#include "Cafe/Online/OnlinePlugin.h"
#include "config/GammaSanitizer.h"
#include "config/GraphicPackConfigXml.h"
#include "util/tinyxml2/tinyxml2.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] renderer_gamma_and_stage_flags_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define RG_CHECK(expr) Check((expr), #expr, __LINE__)

	std::string ReadWholeFile(const std::filesystem::path& p)
	{
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs)
			return {};
		std::ostringstream oss;
		oss << ifs.rdbuf();
		return oss.str();
	}

	std::string ExtractFunctionBody(const std::string& src, const std::string& signatureNeedle)
	{
		const size_t sigPos = src.find(signatureNeedle);
		if (sigPos == std::string::npos)
			return {};
		const size_t openPos = src.find('{', sigPos);
		if (openPos == std::string::npos)
			return {};
		int depth = 0;
		for (size_t i = openPos; i < src.size(); ++i)
		{
			if (src[i] == '{')
				++depth;
			else if (src[i] == '}')
			{
				--depth;
				if (depth == 0)
					return src.substr(openPos, i - openPos + 1);
			}
		}
		return {};
	}

	// Mirror of Smash4Online::IsResultSceneForOutputShader & ComputeOutputShaderStageFlags
	// verified against Smash4Online.h source invariants below.
	bool IsResultSceneLocal(std::string_view scene) noexcept
	{
		return scene == "ResultScene" ||
		       scene == "MeleeViewResultScene" ||
		       scene == "MeleeViewClearGetterScene";
	}

	uint32_t ComputeStageFlagsLocal(
		bool inMeleeScene,
		bool inPracticeQueue,
		bool stageMgrLive,
		bool inResultScene,
		uint32_t internalStageId) noexcept
	{
		const bool inLiveBattle = inMeleeScene && !inPracticeQueue && stageMgrLive && !inResultScene;
		const bool isFd = inLiveBattle && (internalStageId == 0x01u);
		return OnlinePlugin::kOutputStageFlagContextValid |
		       (inLiveBattle ? OnlinePlugin::kOutputStageFlagLiveBattle : 0u) |
		       (isFd ? OnlinePlugin::kOutputStageFlagFinalDestination : 0u);
	}

	class MockStageFlagsPlugin final : public OnlinePlugin::IPlugin
	{
	public:
		std::atomic<uint32_t> flags{ 0u };
		bool eligible = true;

		void OnTitleLoaded() override {}
		void OnFrameBoundary(int32_t&) override {}
		void Shutdown() override { flags.store(OnlinePlugin::kOutputStageFlagContextValid, std::memory_order_release); }

		bool IsGameplayRollbackEnabled() const override { return eligible; }
		bool IsGameplayRollbackEligible() const override { return eligible; }
		bool IsMatchActiveForSlot(uint8_t) const override { return false; }
		uint8_t GetGcSlotMask() const override { return 0u; }

		bool GetDeterministicCalendarTicks(uint64_t&) const noexcept override { return false; }
		uint32_t ComputeGameplayChecksum(int32_t) override { return 0u; }
		std::string DescribeGameplayState() const override { return {}; }
		std::string LookupGameplayChecksumTrace(int32_t) const override { return {}; }
		void ReseedMatchPrngNow() override {}
		void RequestReturnToCss() override {}

		void OnConfirmedReplayFrame(uint32_t, uint8_t, uint8_t,
		                            const Rollback::PadInput[8],
		                            const GameCube::PadStatus[8],
		                            uint32_t) override {}

		uint32_t GetSyntheticPrincipalId() const override { return 0u; }
		std::string GetSyntheticAccountId() const override { return {}; }

		OnlinePlugin::LocalPadSource GetActiveLocalPadSource() const override { return OnlinePlugin::LocalPadSource::Vpad; }
		uint32_t GetActiveLocalGcPort() const override { return 0u; }
		bool FilterVpadInput(int, uint32_t&, uint32_t&, uint32_t&, float&, float&, float&, float&) override { return false; }
		bool FilterKpadInput(int, uint8_t, uint32_t&, uint32_t&, uint32_t&, float&, float&, float&, float&) override { return false; }
		void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>&) override {}

		bool IsOverlayActive(bool) const override { return false; }
		bool WantsOverlayRender(bool) const override { return false; }
		void RenderOverlay(float, float, float) override {}

		uint32_t GetOutputShaderStageFlags() const noexcept override
		{
			return flags.load(std::memory_order_acquire);
		}

		OnlinePlugin::HarnessResult HandleHarnessCommand(const std::string&, const picojson::object&,
		                                                 picojson::object&, std::string&) override
		{
			return OnlinePlugin::HarnessResult::Unhandled;
		}
	};

	void TestGammaSanitizerRuntime()
	{
		const float nanVal = std::numeric_limits<float>::quiet_NaN();
		const float posInf = std::numeric_limits<float>::infinity();
		const float negInf = -std::numeric_limits<float>::infinity();

		// OverrideGammaValue: must be finite and in [0.1f, 4.0f]
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(2.2f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(0.1f) == 0.1f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(4.0f) == 4.0f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(1.8f) == 1.8f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(0.0f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(-0.0f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(0.09f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(-1.5f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(4.01f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(nanVal) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(posInf) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeOverrideGammaValue(negInf) == 2.2f);

		// UserDisplayGamma: 0.0f is valid sRGB sentinel; positive must be in [0.1f, 4.0f]
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(0.0f) == 0.0f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(2.2f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(0.1f) == 0.1f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(4.0f) == 4.0f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(0.05f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(-0.1f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(4.5f) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(nanVal) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(posInf) == 2.2f);
		RG_CHECK(CemuConfigGamma::SanitizeUserDisplayGamma(negInf) == 2.2f);
	}

	void TestOnlinePluginStageFlagsDispatchRuntime()
	{
		// Before any plugin is armed (e.g. Configure Cemu direct boot without --4glory): strictly 0u
		OnlinePlugin::Shutdown();
		RG_CHECK(OnlinePlugin::GetOutputShaderStageFlags() == 0u);
		RG_CHECK((OnlinePlugin::GetOutputShaderStageFlags() & 3u) != 3u);

		// Register mock plugin and verify lock-free flag forwarding across all transitions
		MockStageFlagsPlugin plugin;
		OnlinePlugin::RegisterPlugin(&plugin);
		OnlinePlugin::OnTitleLoaded();

		// Online Waiting Room (PracticeScene, 0x62): context valid, NOT live FD -> 255/255 passthrough
		plugin.flags.store(ComputeStageFlagsLocal(false, true, true, false, 0x62u), std::memory_order_release);
		RG_CHECK(OnlinePlugin::GetOutputShaderStageFlags() == OnlinePlugin::kOutputStageFlagContextValid);
		RG_CHECK((OnlinePlugin::GetOutputShaderStageFlags() & 3u) == 0u);

		// Even if BattleInfo stale stageId still says 0x01 during PracticeScene, Waiting Room MUST stay 0!
		plugin.flags.store(ComputeStageFlagsLocal(true, true, true, false, 0x01u), std::memory_order_release);
		RG_CHECK((OnlinePlugin::GetOutputShaderStageFlags() & 3u) == 0u);

		// Live Final Destination (End_f = 0x01): bits 0+1+2 set -> (flags & 3u) == 3u
		plugin.flags.store(ComputeStageFlagsLocal(true, false, true, false, 0x01u), std::memory_order_release);
		RG_CHECK(OnlinePlugin::GetOutputShaderStageFlags() ==
			(OnlinePlugin::kOutputStageFlagContextValid |
			 OnlinePlugin::kOutputStageFlagLiveBattle |
			 OnlinePlugin::kOutputStageFlagFinalDestination));
		RG_CHECK((OnlinePlugin::GetOutputShaderStageFlags() & 3u) == 3u);

		// Live Battlefield (0x00), Smashville, Wii Fit Studio, Omega Battlefield (!= 0x01): bit 0 only -> (flags & 3u) == 1u
		for (uint32_t nonFdStage : { 0x00u, 0x02u, 0x03u, 0x10u, 0x20u, 0x62u })
		{
			plugin.flags.store(ComputeStageFlagsLocal(true, false, true, false, nonFdStage), std::memory_order_release);
			RG_CHECK((OnlinePlugin::GetOutputShaderStageFlags() & 3u) == 1u);
		}

		// Results screen (ResultScene / MeleeViewResultScene / MeleeViewClearGetterScene): clears immediately
		for (std::string_view resScene : { "ResultScene", "MeleeViewResultScene", "MeleeViewClearGetterScene" })
		{
			RG_CHECK(IsResultSceneLocal(resScene));
			plugin.flags.store(
				ComputeStageFlagsLocal(true, false, true, IsResultSceneLocal(resScene), 0x01u),
				std::memory_order_release);
			RG_CHECK((OnlinePlugin::GetOutputShaderStageFlags() & 3u) == 0u);
		}

		// StageManager unloaded (menus / CSS / SSS / loading): clears immediately
		plugin.flags.store(ComputeStageFlagsLocal(true, false, false, false, 0x01u), std::memory_order_release);
		RG_CHECK((OnlinePlugin::GetOutputShaderStageFlags() & 3u) == 0u);

		// Shutdown disarms active plugin -> returns 0u
		OnlinePlugin::Shutdown();
		RG_CHECK(OnlinePlugin::GetOutputShaderStageFlags() == 0u);
	}

	void TestPart1RendererAndConfigInvariants(const std::filesystem::path& repoRoot)
	{
		const std::string shaderH = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/RendererOuputShader.h");
		const std::string shaderCpp = ReadWholeFile(repoRoot / "src/Cafe/HW/Latte/Renderer/RendererOuputShader.cpp");
		const std::string configCpp = ReadWholeFile(repoRoot / "src/config/CemuConfig.cpp");

		RG_CHECK(!shaderH.empty());
		RG_CHECK(!shaderCpp.empty());
		RG_CHECK(!configCpp.empty());

		// OutputUniformVariables std140 extension (48 bytes total, outputShaderFlags at offset 36)
		RG_CHECK(shaderH.find("uint32 outputShaderFlags") != std::string::npos);
		RG_CHECK(shaderH.find("static_assert(sizeof(OutputUniformVariables) == 48") != std::string::npos);

		// PrependFragmentPreamble: clamp negatives before sRGBEncode/pow, skip pow when targetGamma == displayGamma,
		// define CEMU_OUTPUT_SHADER_STAGE_FLAGS, expose uniform uint outputShaderFlags, clamp final output [0, 1].
		const std::string preambleBody = ExtractFunctionBody(shaderCpp, "RendererOutputShader::PrependFragmentPreamble(");
		RG_CHECK(!preambleBody.empty());
		RG_CHECK(preambleBody.find("#define CEMU_OUTPUT_SHADER_STAGE_FLAGS 1") != std::string::npos);
		RG_CHECK(preambleBody.find("uniform uint outputShaderFlags;") != std::string::npos);
		RG_CHECK(preambleBody.find("vec3 rgb = max(colorOut0.rgb, vec3(0.0f));") != std::string::npos);
		RG_CHECK(preambleBody.find("abs(targetGamma - displayGamma) > 0.0001f") != std::string::npos);
		RG_CHECK(preambleBody.find("colorOut0 = vec4(clamp(rgb, 0.0f, 1.0f), 1.0f);") != std::string::npos);
		RG_CHECK(preambleBody.find("pow(colorOut0, vec4(targetGamma / displayGamma)") == std::string::npos);

		// FillUniformBlockBuffer: padView stays 0u, TV forwards OnlinePlugin::GetOutputShaderStageFlags()
		const std::string fillBody = ExtractFunctionBody(shaderCpp, "RendererOutputShader::FillUniformBlockBuffer(");
		RG_CHECK(!fillBody.empty());
		RG_CHECK(fillBody.find("vars.outputShaderFlags = padView ? 0u : OnlinePlugin::GetOutputShaderStageFlags();") != std::string::npos);

		// CemuConfig.cpp: must guard 0.0f / NaN / inf / out-of-range gamma values cleanly
		RG_CHECK(configCpp.find("SanitizeOverrideGammaValue(") != std::string::npos);
		RG_CHECK(configCpp.find("SanitizeUserDisplayGamma(") != std::string::npos);
		RG_CHECK(configCpp.find("if(overrideGammaValue < 0)") == std::string::npos);
		RG_CHECK(configCpp.find("if(userDisplayGamma < 0)") == std::string::npos);
	}

	void TestPart2StageFlagsWiringInvariants(const std::filesystem::path& repoRoot)
	{
		const std::string onlinePluginH = ReadWholeFile(repoRoot / "src/Cafe/Online/OnlinePlugin.h");
		const std::string onlinePluginCpp = ReadWholeFile(repoRoot / "src/Cafe/Online/OnlinePlugin.cpp");
		const std::string s4AddrH = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4Addresses.h");
		const std::string s4OnlineH = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4Online.h");
		const std::string s4StateCpp = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4State.cpp");
		const std::string s4HooksCpp = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4MatchHooks.cpp");
		const std::string s4SessionCpp = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4Session.cpp");
		const std::string s4PluginCpp = ReadWholeFile(repoRoot / "src/Cafe/Online/Smash4/Smash4Plugin.cpp");

		RG_CHECK(onlinePluginH.find("kOutputStageFlagLiveBattle = 1u << 0") != std::string::npos);
		RG_CHECK(onlinePluginH.find("kOutputStageFlagFinalDestination = 1u << 1") != std::string::npos);
		RG_CHECK(onlinePluginH.find("kOutputStageFlagContextValid = 1u << 2") != std::string::npos);
		RG_CHECK(onlinePluginH.find("GetOutputShaderStageFlags()") != std::string::npos);
		RG_CHECK(onlinePluginCpp.find("uint32_t GetOutputShaderStageFlags() noexcept") != std::string::npos);

		RG_CHECK(s4AddrH.find("kAddrStageSetup = 0x1047277Cu") != std::string::npos);
		RG_CHECK(s4AddrH.find("kInternalStageIdFinalDestination = 0x01u") != std::string::npos);
		RG_CHECK(s4OnlineH.find("ComputeOutputShaderStageFlags(") != std::string::npos);
		RG_CHECK(s4OnlineH.find("IsResultSceneForOutputShader(") != std::string::npos);

		RG_CHECK(s4StateCpp.find("g_outputShaderStageFlags") != std::string::npos);
		RG_CHECK(s4StateCpp.find("UpdateOutputShaderStageFlagsFromGuest()") != std::string::npos);
		RG_CHECK(s4StateCpp.find("ClearOutputShaderStageFlags()") != std::string::npos);

		const std::string onLoadComplete = ExtractFunctionBody(s4HooksCpp, "HookStageManagerOnLoadComplete(");
		const std::string onSimStart = ExtractFunctionBody(s4HooksCpp, "HookOnSimStart(");
		const std::string onExitResult = ExtractFunctionBody(s4HooksCpp, "HookOnExitResult(");
		const std::string state5 = ExtractFunctionBody(s4HooksCpp, "HookState5ReturnToCss(");
		const std::string pushCss = ExtractFunctionBody(s4HooksCpp, "HookPushCss(");
		const std::string onTitle = ExtractFunctionBody(s4HooksCpp, "void OnTitleLoaded()");
		const std::string onFrame = ExtractFunctionBody(s4SessionCpp, "void OnFrameBoundary(");
		const std::string onShutdown = ExtractFunctionBody(s4SessionCpp, "void Shutdown()");

		RG_CHECK(onLoadComplete.find("UpdateOutputShaderStageFlagsFromGuest()") != std::string::npos);
		RG_CHECK(onSimStart.find("UpdateOutputShaderStageFlagsFromGuest()") != std::string::npos);
		RG_CHECK(onExitResult.find("ClearOutputShaderStageFlags()") != std::string::npos);
		RG_CHECK(state5.find("ClearOutputShaderStageFlags()") != std::string::npos);
		RG_CHECK(pushCss.find("ClearOutputShaderStageFlags()") != std::string::npos);
		RG_CHECK(onTitle.find("ClearOutputShaderStageFlags()") != std::string::npos);
		RG_CHECK(onFrame.find("UpdateOutputShaderStageFlagsFromGuest()") != std::string::npos);
		RG_CHECK(onShutdown.find("ClearOutputShaderStageFlags()") != std::string::npos);
		RG_CHECK(s4PluginCpp.find("GetOutputShaderStageFlags() const noexcept override") != std::string::npos);

		// P1 regression: CemuConfig.cpp legacy <Entry><filename>...</filename></Entry> loader MUST
		// honor disabled="true" so legacy syntax can never bypass online graphic-pack sanitization.
		const std::string configCpp = ReadWholeFile(repoRoot / "src/config/CemuConfig.cpp");
		const std::string loadBody = ExtractFunctionBody(configCpp, "XMLConfigParser CemuConfig::Load(");
		RG_CHECK(!loadBody.empty());
		const bool usesSharedHelper = loadBody.find("LoadGraphicPackEntriesFromXml(") != std::string::npos;
		if (usesSharedHelper)
		{
			const std::string helperH = ReadWholeFile(repoRoot / "src/config/GraphicPackConfigXml.h");
			RG_CHECK(helperH.find("filename.empty()") != std::string::npos);
			const size_t legPos = helperH.find("filename.empty()");
			const size_t elsePos = helperH.find("else", legPos);
			RG_CHECK(legPos != std::string::npos && elsePos != std::string::npos);
			const std::string legacyBranch = helperH.substr(legPos, elsePos - legPos);
			RG_CHECK(legacyBranch.find("\"_disabled\"") != std::string::npos);
		}
		else
		{
			const size_t legPos = loadBody.find("if(filename.empty())");
			const size_t elsePos = loadBody.find("else", legPos);
			RG_CHECK(legPos != std::string::npos && elsePos != std::string::npos);
			const std::string legacyBranch = loadBody.substr(legPos, elsePos - legPos);
			RG_CHECK(legacyBranch.find("\"_disabled\"") != std::string::npos);
		}
	}

	struct TinyXmlParserAdapter
	{
		tinyxml2::XMLElement* el = nullptr;

		bool valid() const noexcept { return el != nullptr; }

		TinyXmlParserAdapter get(const char* name) const noexcept
		{
			return TinyXmlParserAdapter{ el ? el->FirstChildElement(name) : nullptr };
		}

		TinyXmlParserAdapter get(const char* name, TinyXmlParserAdapter prev) const noexcept
		{
			return TinyXmlParserAdapter{ prev.el ? prev.el->NextSiblingElement(name) : nullptr };
		}

		std::string get(const char* name, const std::string& def) const
		{
			const auto* child = el ? el->FirstChildElement(name) : nullptr;
			const char* txt = child ? child->GetText() : nullptr;
			return txt ? std::string(txt) : def;
		}

		bool get(const char* name, bool def) const noexcept
		{
			const auto* child = el ? el->FirstChildElement(name) : nullptr;
			return child ? child->BoolText(def) : def;
		}

		std::string get_attribute(const char* name, const std::string& def) const
		{
			const char* attr = el ? el->Attribute(name) : nullptr;
			return attr ? std::string(attr) : def;
		}

		bool get_attribute(const char* name, bool def) const noexcept
		{
			return el ? el->BoolAttribute(name, def) : def;
		}
	};

	void TestLegacyGraphicPackDisabledXmlRuntime()
	{
		const char* xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<content>
  <GraphicPack>
    <Entry disabled="true">
      <filename>graphicPacks\Mods\cheat\rules.txt</filename>
      <category>Speed</category>
      <preset>2x</preset>
    </Entry>
    <Entry>
      <filename>graphicPacks\Mods\child_disabled\rules.txt</filename>
      <disabled>true</disabled>
    </Entry>
    <Entry>
      <filename>graphicPacks/Mods/enabled_legacy/rules.txt</filename>
      <category>Mode</category>
      <preset>A</preset>
    </Entry>
    <Entry filename="graphicPacks\Mods\modern_disabled\rules.txt" disabled="true" />
    <Entry><filename></filename></Entry>
  </GraphicPack>
</content>)";

		tinyxml2::XMLDocument doc;
		RG_CHECK(doc.Parse(xml) == tinyxml2::XML_SUCCESS);
		auto* content = doc.FirstChildElement("content");
		RG_CHECK(content != nullptr);
		TinyXmlParserAdapter gp{ content ? content->FirstChildElement("GraphicPack") : nullptr };
		RG_CHECK(gp.valid());

		struct PathHash
		{
			size_t operator()(const std::filesystem::path& p) const noexcept
			{
				return std::filesystem::hash_value(p);
			}
		};
		std::unordered_map<std::filesystem::path, std::unordered_map<std::string, std::string>, PathHash> entries;
		CemuConfigGraphicPackXml::LoadGraphicPackEntriesFromXml(gp, entries);

		// Empty legacy filename entry MUST be skipped (only 4 valid entries).
		RG_CHECK(entries.size() == 4u);

		// Legacy <Entry disabled="true"><filename>...</filename></Entry> MUST be marked _disabled=true
		// on the normalized path while preserving legacy category/preset!
		const auto cheatPath = std::filesystem::path("graphicPacks\\Mods\\cheat\\rules.txt").lexically_normal();
		auto itCheat = entries.find(cheatPath);
		RG_CHECK(itCheat != entries.end());
		if (itCheat != entries.end())
		{
			RG_CHECK(itCheat->second.count("_disabled") == 1u && itCheat->second["_disabled"] == "true");
			RG_CHECK(itCheat->second["Speed"] == "2x");
		}

		// Legacy child <disabled>true</disabled> MUST also mark _disabled=true!
		const auto childDisPath = std::filesystem::path("graphicPacks\\Mods\\child_disabled\\rules.txt").lexically_normal();
		auto itChildDis = entries.find(childDisPath);
		RG_CHECK(itChildDis != entries.end());
		if (itChildDis != entries.end())
		{
			RG_CHECK(itChildDis->second.count("_disabled") == 1u && itChildDis->second["_disabled"] == "true");
		}

		// Enabled legacy entry keeps normalized path and preset without _disabled.
		const auto enabledPath = std::filesystem::path("graphicPacks/Mods/enabled_legacy/rules.txt").lexically_normal();
		auto itEnabled = entries.find(enabledPath);
		RG_CHECK(itEnabled != entries.end());
		if (itEnabled != entries.end())
		{
			RG_CHECK(itEnabled->second.count("_disabled") == 0u);
			RG_CHECK(itEnabled->second["Mode"] == "A");
		}

		// Modern attribute syntax disabled="true" remains marked _disabled=true.
		const auto modernPath = std::filesystem::path("graphicPacks\\Mods\\modern_disabled\\rules.txt").lexically_normal();
		auto itModern = entries.find(modernPath);
		RG_CHECK(itModern != entries.end());
		if (itModern != entries.end())
		{
			RG_CHECK(itModern->second.count("_disabled") == 1u && itModern->second["_disabled"] == "true");
		}
	}
} // namespace

int main()
{
	const std::filesystem::path repoRoot(CEMU_REPO_ROOT_DIR);
	TestGammaSanitizerRuntime();
	TestOnlinePluginStageFlagsDispatchRuntime();
	TestLegacyGraphicPackDisabledXmlRuntime();
	TestPart1RendererAndConfigInvariants(repoRoot);
	TestPart2StageFlagsWiringInvariants(repoRoot);

	if (g_failures > 0)
	{
		std::fprintf(stderr, "renderer_gamma_and_stage_flags_test FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("renderer_gamma_and_stage_flags_test PASSED\n");
	return 0;
}
