// Regression tests for v0.3.41 Vulkan GPL & Direct SPIR-V fixes:
// 1. VulkanGplCache::GetTopologyClass(RECTS) != GetTopologyClass(TRIANGLES)
//    and CalculateMinimalHash distinguishes TRIANGLES vs RECTS mid-sequence.
// 2. LatteSpirv::TranslateToSpirv with REMAPPED uniformMode and cnt == 0
//    omits the empty remapped array member instead of emitting a 16-byte ivec4
//    at Offset 0 overlapping WindowSpaceTransform (VUID-StandaloneSpirv-Offset-04687).
// 3. LatteSpirv::TranslateToSpirv with strictMul=true guards non-finite (Inf/NaN)
//    literal operands via EmitFMulNonIEEE (OpFOrdEqual + OpSelect) while keeping
//    the finite-literal fast path (bare OpFMul).

#include "Common/precompiled.h"
#include "Cafe/HW/Latte/Core/LatteConst.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LatteShaderAssembly.h"
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerInternal.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerInstructions.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanDeviceConfig.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanGplCache.h"
#include "Cafe/HW/Latte/SpirvTranslator/LatteSpirvTranslator.h"
#include "config/CemuConfig.h"

#include <glslang/SPIRV/spirv.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

// Symbols that normally live in main.cpp; never reached by these unit tests.
std::atomic_bool g_isGPUInitFinished = false;
void HandlePostUpdate() {}
void CemuCommonInit() {}
#if defined(_WIN32)
void requireConsole() {}
#endif

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vulkan_gpl_spirv_fixes_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define VKFIX_CHECK(expr) Check((expr), #expr, __LINE__)

	void TestTopologyClassAndMinimalHashRects()
	{
		using Prim = Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE;

		const uint32 pointsClass = VulkanGplCache::GetTopologyClass(Prim::POINTS);
		const uint32 linesClass = VulkanGplCache::GetTopologyClass(Prim::LINES);
		const uint32 lineStripClass = VulkanGplCache::GetTopologyClass(Prim::LINE_STRIP);
		const uint32 trianglesClass = VulkanGplCache::GetTopologyClass(Prim::TRIANGLES);
		const uint32 triStripClass = VulkanGplCache::GetTopologyClass(Prim::TRIANGLE_STRIP);
		const uint32 quadsClass = VulkanGplCache::GetTopologyClass(Prim::QUADS);
		const uint32 rectsClass = VulkanGplCache::GetTopologyClass(Prim::RECTS);

		VKFIX_CHECK(pointsClass == 0u);
		VKFIX_CHECK(linesClass == 1u);
		VKFIX_CHECK(lineStripClass == 1u);
		VKFIX_CHECK(trianglesClass == 2u);
		VKFIX_CHECK(triStripClass == 2u);
		VKFIX_CHECK(quadsClass == 2u);
		VKFIX_CHECK(rectsClass == 3u);
		VKFIX_CHECK(rectsClass != trianglesClass);

		LatteContextRegister lcrTriangles{};
		lcrTriangles.VGT_PRIMITIVE_TYPE.set_PRIMITIVE_MODE(Prim::TRIANGLES);
		LatteContextRegister lcrRects{};
		lcrRects.VGT_PRIMITIVE_TYPE.set_PRIMITIVE_MODE(Prim::RECTS);

		const uint64 hTri = VulkanGplCache::CalculateMinimalHash(nullptr, lcrTriangles);
		const uint64 hRects = VulkanGplCache::CalculateMinimalHash(nullptr, lcrRects);
		VKFIX_CHECK(hTri != hRects);
	}

	struct SpirvInspection
	{
		bool validHeader = false;
		bool hasBlockStruct = false;
		bool hasDuplicateBlockMemberOffset = false;
		uint32_t duplicateOffsetStructId = 0;
		uint32_t duplicateOffsetValue = 0;
		uint32_t fordEqualCount = 0;
		uint32_t selectCount = 0;
		uint32_t fmulCount = 0;
	};

	SpirvInspection InspectSpirv(const std::vector<uint32_t>& words)
	{
		SpirvInspection res{};
		if (words.size() < 5 || words[0] != spv::MagicNumber)
			return res;
		res.validHeader = true;

		std::set<uint32_t> blockStructIds;
		std::map<uint32_t, std::map<uint32_t, uint32_t>> memberOffsets; // structId -> (memberIdx -> byteOffset)

		size_t i = 5;
		while (i < words.size())
		{
			const uint32_t w0 = words[i];
			const uint32_t wordCount = w0 >> 16;
			const uint32_t opcode = w0 & 0xFFFFu;
			if (wordCount == 0 || i + wordCount > words.size())
			{
				res.validHeader = false;
				return res;
			}

			if (opcode == spv::OpDecorate && wordCount >= 3)
			{
				const uint32_t targetId = words[i + 1];
				const uint32_t decoration = words[i + 2];
				if (decoration == spv::DecorationBlock)
					blockStructIds.insert(targetId);
			}
			else if (opcode == spv::OpMemberDecorate && wordCount >= 5)
			{
				const uint32_t structId = words[i + 1];
				const uint32_t memberIdx = words[i + 2];
				const uint32_t decoration = words[i + 3];
				if (decoration == spv::DecorationOffset)
					memberOffsets[structId][memberIdx] = words[i + 4];
			}
			else if (opcode == spv::OpFOrdEqual)
			{
				++res.fordEqualCount;
			}
			else if (opcode == spv::OpSelect)
			{
				++res.selectCount;
			}
			else if (opcode == spv::OpFMul)
			{
				++res.fmulCount;
			}

			i += wordCount;
		}

		for (uint32_t sid : blockStructIds)
		{
			res.hasBlockStruct = true;
			std::set<uint32_t> seenOffsets;
			auto it = memberOffsets.find(sid);
			if (it == memberOffsets.end())
				continue;
			for (const auto& [memberIdx, byteOff] : it->second)
			{
				if (!seenOffsets.insert(byteOff).second)
				{
					res.hasDuplicateBlockMemberOffset = true;
					res.duplicateOffsetStructId = sid;
					res.duplicateOffsetValue = byteOff;
				}
			}
		}

		return res;
	}

	struct MinimalVsFixture
	{
		LatteDecompilerShader shader{ LatteConst::ShaderType::Vertex };
		LatteDecompilerOutput_t output{};
		LatteDecompilerOptions options{};
		LatteContextRegister regs{};
		LatteDecompilerShaderContext ctx{};

		MinimalVsFixture()
		{
			shader.isStateless = true;
			shader.uniformMode = LATTE_DECOMPILER_UNIFORM_MODE_REMAPPED;
			output.shader = &shader;
			output.shaderType = LatteConst::ShaderType::Vertex;
			output.resourceMappingVK.setIndex = 0;
			output.resourceMappingVK.uniformVarsBufferBindingPoint = 0;

			options.stateIndependentMode = true;
			options.useDirectSpirv = true;
			options.strictMul = true;

			ctx.output = &output;
			ctx.shader = &shader;
			ctx.shaderType = LatteConst::ShaderType::Vertex;
			ctx.options = &options;
			ctx.contextRegisters = regs.GetRawView();
			ctx.contextRegistersNew = &regs;
			ctx.hasUniformVarBlock = true;
			ctx.analyzer.gprUseMask[0] = 0x3u; // R0 (gl_VertexID) and R1 live
		}

		void AddPositionExport(uint32_t srcGpr, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3)
		{
			LatteDecompilerCFInstruction exp{};
			exp.type = GPU7_CF_INST_EXPORT_DONE;
			exp.exportType = 1;
			exp.exportArrayBase = GPU7_DECOMPILER_CF_EXPORT_BASE_POSITION;
			exp.exportSourceGPR = srcGpr;
			exp.exportComponentSel[0] = c0;
			exp.exportComponentSel[1] = c1;
			exp.exportComponentSel[2] = c2;
			exp.exportComponentSel[3] = c3;
			ctx.cfInstructions.push_back(std::move(exp));
		}
	};

	void TestSpirvRemappedZeroCountNoOffsetOverlap()
	{
		MinimalVsFixture fix;
		// REMAPPED uniform mode with 0 remapped entries must not emit an overlapping Offset 0 ivec4.
		fix.shader.uniformMode = LATTE_DECOMPILER_UNIFORM_MODE_REMAPPED;
		fix.shader.list_remappedUniformEntries.clear();
		fix.AddPositionExport(0, 4, 4, 4, 5); // (0, 0, 0, 1)

		std::vector<uint32_t> spirv;
		const char* rejectReason = nullptr;
		const bool ok = LatteSpirv::TranslateToSpirv(&fix.ctx, &fix.shader, spirv, &rejectReason);
		VKFIX_CHECK(ok);
		if (!ok)
		{
			std::fprintf(stderr, "  TranslateToSpirv rejected: %s\n", rejectReason ? rejectReason : "(null)");
			return;
		}

		VKFIX_CHECK(fix.output.uniformOffsetsVK.offset_remapped == -1);
		VKFIX_CHECK(fix.output.uniformOffsetsVK.offset_windowSpaceToClipSpaceTransform == 0);

		const SpirvInspection insp = InspectSpirv(spirv);
		VKFIX_CHECK(insp.validHeader);
		VKFIX_CHECK(insp.hasBlockStruct);
		VKFIX_CHECK(!insp.hasDuplicateBlockMemberOffset);
	}

	void TestSpirvStrictMulNonFiniteLiteralGuard()
	{
		// Case A: ALU_OP2_INST_MUL with +Inf literal (0x7F800000) under strictMul=true
		// must emit the 0*Inf->0 non-IEEE guard (OpFOrdEqual + OpSelect).
		{
			MinimalVsFixture fix;
			fix.options.strictMul = true;

			LatteDecompilerCFInstruction aluCf{};
			aluCf.type = GPU7_CF_INST_ALU;
			LatteDecompilerALUInstruction mul{};
			mul.isOP3 = false;
			mul.opcode = ALU_OP2_INST_MUL;
			mul.destGpr = 1;
			mul.destElem = 0;
			mul.writeMask = 1;
			mul.isLastInstructionOfGroup = true;
			mul.sourceOperand[0].sel = 0; // R0.x (gl_VertexID, non-constant)
			mul.sourceOperand[0].chan = 0;
			mul.sourceOperand[1].sel = GPU7_ALU_SRC_LITERAL;
			mul.sourceOperand[1].chan = 0;
			mul.literalData.w[0] = 0x7F800000u; // +Inf
			aluCf.instructionsALU.push_back(mul);
			fix.ctx.cfInstructions.push_back(std::move(aluCf));
			fix.ctx.cfInstructions[0].instructionsALU[0].cfInstruction = &fix.ctx.cfInstructions[0];
			fix.AddPositionExport(1, 0, 4, 4, 5); // (R1.x, 0, 0, 1)

			std::vector<uint32_t> spirv;
			const char* rejectReason = nullptr;
			const bool ok = LatteSpirv::TranslateToSpirv(&fix.ctx, &fix.shader, spirv, &rejectReason);
			VKFIX_CHECK(ok);
			if (ok)
			{
				const SpirvInspection insp = InspectSpirv(spirv);
				VKFIX_CHECK(insp.validHeader);
				VKFIX_CHECK(insp.fordEqualCount >= 1u);
				VKFIX_CHECK(insp.selectCount >= 1u);
			}
		}

		// Case B: ALU_OP3_INST_MULADD with qNaN literal (0x7FC00000) under strictMul=true
		// must also emit the non-IEEE guard (OpFOrdEqual + OpSelect).
		{
			MinimalVsFixture fix;
			fix.options.strictMul = true;

			LatteDecompilerCFInstruction aluCf{};
			aluCf.type = GPU7_CF_INST_ALU;
			LatteDecompilerALUInstruction mad{};
			mad.isOP3 = true;
			mad.opcode = ALU_OP3_INST_MULADD;
			mad.destGpr = 1;
			mad.destElem = 0;
			mad.writeMask = 1;
			mad.isLastInstructionOfGroup = true;
			mad.sourceOperand[0].sel = 0; // R0.x (non-constant)
			mad.sourceOperand[0].chan = 0;
			mad.sourceOperand[1].sel = GPU7_ALU_SRC_LITERAL;
			mad.sourceOperand[1].chan = 0;
			mad.literalData.w[0] = 0x7FC00000u; // qNaN
			mad.sourceOperand[2].sel = 248; // GPU7_ALU_SRC_CONST_0F
			mad.sourceOperand[2].chan = 0;
			aluCf.instructionsALU.push_back(mad);
			fix.ctx.cfInstructions.push_back(std::move(aluCf));
			fix.ctx.cfInstructions[0].instructionsALU[0].cfInstruction = &fix.ctx.cfInstructions[0];
			fix.AddPositionExport(1, 0, 4, 4, 5);

			std::vector<uint32_t> spirv;
			const char* rejectReason = nullptr;
			const bool ok = LatteSpirv::TranslateToSpirv(&fix.ctx, &fix.shader, spirv, &rejectReason);
			VKFIX_CHECK(ok);
			if (ok)
			{
				const SpirvInspection insp = InspectSpirv(spirv);
				VKFIX_CHECK(insp.validHeader);
				VKFIX_CHECK(insp.fordEqualCount >= 1u);
				VKFIX_CHECK(insp.selectCount >= 1u);
			}
		}

		// Case C (control): ALU_OP2_INST_MUL with finite literal 2.0f (0x40000000) under strictMul=true
		// keeps the finite-constant fast path in EmitFMulNonIEEE (no OpFOrdEqual / OpSelect needed).
		{
			MinimalVsFixture fix;
			fix.options.strictMul = true;

			LatteDecompilerCFInstruction aluCf{};
			aluCf.type = GPU7_CF_INST_ALU;
			LatteDecompilerALUInstruction mul{};
			mul.isOP3 = false;
			mul.opcode = ALU_OP2_INST_MUL;
			mul.destGpr = 1;
			mul.destElem = 0;
			mul.writeMask = 1;
			mul.isLastInstructionOfGroup = true;
			mul.sourceOperand[0].sel = 0; // R0.x
			mul.sourceOperand[0].chan = 0;
			mul.sourceOperand[1].sel = GPU7_ALU_SRC_LITERAL;
			mul.sourceOperand[1].chan = 0;
			mul.literalData.w[0] = 0x40000000u; // 2.0f (finite)
			aluCf.instructionsALU.push_back(mul);
			fix.ctx.cfInstructions.push_back(std::move(aluCf));
			fix.ctx.cfInstructions[0].instructionsALU[0].cfInstruction = &fix.ctx.cfInstructions[0];
			fix.AddPositionExport(1, 0, 4, 4, 5);

			std::vector<uint32_t> spirv;
			const char* rejectReason = nullptr;
			const bool ok = LatteSpirv::TranslateToSpirv(&fix.ctx, &fix.shader, spirv, &rejectReason);
			VKFIX_CHECK(ok);
			if (ok)
			{
				const SpirvInspection insp = InspectSpirv(spirv);
				VKFIX_CHECK(insp.validHeader);
				VKFIX_CHECK(insp.fordEqualCount == 0u);
				VKFIX_CHECK(insp.selectCount == 0u);
				VKFIX_CHECK(insp.fmulCount >= 1u);
			}
		}
	}

	void TestDirectSpirvConfigAndShaderPipelineModeWithoutRenderer()
	{
		// Reproduces VulkanRenderer::VulkanRenderer() precondition where g_renderer is still nullptr.
		// Calling LatteShader_IsDirectSpirvEnabled() there always returned false, misclassifying every
		// Turing+/RADV Direct-SPIR-V client as stateless_gpl_glsl.
		VKFIX_CHECK(g_renderer == nullptr);
		VKFIX_CHECK(!LatteShader_IsDirectSpirvEnabled());

		const char* envOverride = std::getenv("CEMU_VK_SPIRV_TRANSLATOR");
		if (envOverride && *envOverride)
			return;

		const bool prevCfg = GetConfig().vk_spirv_translator.GetValue();

		GetConfig().vk_spirv_translator.SetValue(true);
		VKFIX_CHECK(LatteShader_IsDirectSpirvConfigEnabled());
		{
			const bool statelessGpl = true;
			const auto mode = VulkanDeviceConfig::ClassifyShaderPipelineMode(
				statelessGpl,
				statelessGpl && LatteShader_IsDirectSpirvConfigEnabled(),
				false);
			VKFIX_CHECK(mode == VulkanDeviceConfig::ShaderPipelineMode::StatelessGplSpirv);
			VKFIX_CHECK(std::strcmp(VulkanDeviceConfig::ShaderPipelineModeLogName(mode), "stateless_gpl+spirv") == 0);
			VKFIX_CHECK(std::strcmp(VulkanDeviceConfig::ShaderPipelineModeTelemetryName(mode), "stateless_gpl_spirv") == 0);
		}
		{
			const bool statelessGpl = false;
			const auto legacyMode = VulkanDeviceConfig::ClassifyShaderPipelineMode(
				statelessGpl,
				statelessGpl && LatteShader_IsDirectSpirvConfigEnabled(),
				true);
			VKFIX_CHECK(legacyMode == VulkanDeviceConfig::ShaderPipelineMode::LegacyGpl);
			const auto monoMode = VulkanDeviceConfig::ClassifyShaderPipelineMode(
				statelessGpl,
				statelessGpl && LatteShader_IsDirectSpirvConfigEnabled(),
				false);
			VKFIX_CHECK(monoMode == VulkanDeviceConfig::ShaderPipelineMode::Monolithic);
		}

		GetConfig().vk_spirv_translator.SetValue(false);
		VKFIX_CHECK(!LatteShader_IsDirectSpirvConfigEnabled());
		{
			const bool statelessGpl = true;
			const auto mode = VulkanDeviceConfig::ClassifyShaderPipelineMode(
				statelessGpl,
				statelessGpl && LatteShader_IsDirectSpirvConfigEnabled(),
				false);
			VKFIX_CHECK(mode == VulkanDeviceConfig::ShaderPipelineMode::StatelessGplGlsl);
			VKFIX_CHECK(std::strcmp(VulkanDeviceConfig::ShaderPipelineModeLogName(mode), "stateless_gpl+glsl") == 0);
			VKFIX_CHECK(std::strcmp(VulkanDeviceConfig::ShaderPipelineModeTelemetryName(mode), "stateless_gpl_glsl") == 0);
		}

		GetConfig().vk_spirv_translator.SetValue(prevCfg);
	}
}

int main()
{
	TestTopologyClassAndMinimalHashRects();
	TestSpirvRemappedZeroCountNoOffsetOverlap();
	TestSpirvStrictMulNonFiniteLiteralGuard();
	TestDirectSpirvConfigAndShaderPipelineModeWithoutRenderer();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanGplSpirvFixesTest: %d failure(s)\n", g_failures);
		std::fflush(stdout);
		std::fflush(stderr);
		std::_Exit(1);
	}
	std::printf("CemuVulkanGplSpirvFixesTest: ALL PASS\n");
	std::fflush(stdout);
	std::fflush(stderr);
	std::_Exit(0);
}
