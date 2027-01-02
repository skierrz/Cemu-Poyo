#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderProbe.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/SpirvTranslator/SpirvBuilder.h"

#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"
#include "util/helpers/helpers.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace VulkanShaderProbe
{
	namespace
	{
		VkDeviceSize AlignUp(VkDeviceSize value, VkDeviceSize alignment) noexcept
		{
			if (alignment <= 1u)
				return value;
			return (value + alignment - 1u) & ~(alignment - 1u);
		}

		uint32_t FloatToBeU32(float f) noexcept
		{
			uint32_t bits = 0u;
			std::memcpy(&bits, &f, sizeof(bits));
			return ((bits & 0x000000FFu) << 24u) |
				((bits & 0x0000FF00u) << 8u) |
				((bits & 0x00FF0000u) >> 8u) |
				((bits & 0xFF000000u) >> 24u);
		}

		// Minimal IEEE-754 float32 -> binary16 encoder for probe UV/aux values (0.0, 0.5, 1.0).
		uint16_t FloatToHalf(float f) noexcept
		{
			uint32_t bits = 0u;
			std::memcpy(&bits, &f, sizeof(bits));
			const uint32_t sign = (bits >> 16u) & 0x8000u;
			const int32_t exp = static_cast<int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
			const uint32_t mant = bits & 0x007FFFFFu;
			if (exp <= 0)
				return static_cast<uint16_t>(sign);
			if (exp >= 31)
				return static_cast<uint16_t>(sign | 0x7C00u);
			return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10u) | (mant >> 13u));
		}

		std::optional<std::string> ReadEnvVar(const char* name)
		{
			if (!name)
				return std::nullopt;
#ifdef _WIN32
			char* raw = nullptr;
			size_t len = 0;
			if (_dupenv_s(&raw, &len, name) == 0 && raw != nullptr)
			{
				std::string val(raw);
				std::free(raw);
				return val;
			}
			return std::nullopt;
#else
			const char* raw = std::getenv(name);
			if (!raw)
				return std::nullopt;
			return std::string(raw);
#endif
		}

		uint32_t FindMemoryTypeIndex(
			const VkPhysicalDeviceMemoryProperties& memProps,
			uint32_t typeBits,
			VkMemoryPropertyFlags requiredFlags,
			VkMemoryPropertyFlags preferredFlags,
			VkMemoryPropertyFlags& outSelectedFlags) noexcept
		{
			for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
			{
				const VkMemoryPropertyFlags flags = memProps.memoryTypes[i].propertyFlags;
				if ((typeBits & (1u << i)) != 0u &&
					(flags & (requiredFlags | preferredFlags)) == (requiredFlags | preferredFlags))
				{
					outSelectedFlags = flags;
					return i;
				}
			}
			for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
			{
				const VkMemoryPropertyFlags flags = memProps.memoryTypes[i].propertyFlags;
				if ((typeBits & (1u << i)) != 0u && (flags & requiredFlags) == requiredFlags)
				{
					outSelectedFlags = flags;
					return i;
				}
			}
			outSelectedFlags = 0u;
			return UINT32_MAX;
		}

		VkFormat ChooseDepthStencilFormat(VkPhysicalDevice physDev) noexcept
		{
			const VkFormat candidates[3] = {
				VK_FORMAT_D32_SFLOAT_S8_UINT,
				VK_FORMAT_D24_UNORM_S8_UINT,
				VK_FORMAT_D16_UNORM_S8_UINT,
			};
			for (VkFormat fmt : candidates)
			{
				VkFormatProperties props{};
				vkGetPhysicalDeviceFormatProperties(physDev, fmt, &props);
				if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u)
					return fmt;
			}
			return VK_FORMAT_UNDEFINED;
		}

		bool HasRequiredStatelessEntryPoints() noexcept
		{
			return vkCmdBeginRenderingKHR != nullptr &&
				vkCmdEndRenderingKHR != nullptr &&
				vkCmdSetCullModeEXT != nullptr &&
				vkCmdSetFrontFaceEXT != nullptr &&
				vkCmdSetPrimitiveTopologyEXT != nullptr &&
				vkCmdSetDepthTestEnableEXT != nullptr &&
				vkCmdSetDepthWriteEnableEXT != nullptr &&
				vkCmdSetDepthCompareOpEXT != nullptr &&
				vkCmdSetStencilTestEnableEXT != nullptr &&
				vkCmdSetStencilOpEXT != nullptr &&
				vkCmdSetRasterizerDiscardEnableEXT != nullptr &&
				vkCmdSetDepthBiasEnableEXT != nullptr &&
				vkCmdSetPrimitiveRestartEnableEXT != nullptr;
		}

		// Builds the 4x4 4-quadrant RGBA8 texture:
		// TL=(220,40,40), TR=(40,220,40), BL=(40,80,220), BR=(220,200,40).
		std::array<uint8_t, 4 * 4 * 4> BuildFourQuadrantTexture4x4() noexcept
		{
			std::array<uint8_t, 64> tex{};
			for (uint32_t y = 0; y < 4u; ++y)
			{
				for (uint32_t x = 0; x < 4u; ++x)
				{
					const auto& col = (y < 2u)
						? ((x < 2u) ? kQuadRedRgba : kQuadGreenRgba)
						: ((x < 2u) ? kQuadBlueRgba : kQuadYellowRgba);
					const size_t idx = (static_cast<size_t>(y) * 4u + x) * 4u;
					tex[idx + 0] = col[0];
					tex[idx + 1] = col[1];
					tex[idx + 2] = col[2];
					tex[idx + 3] = col[3];
				}
			}
			return tex;
		}

		// ---- Rung 0 Raw-Integer Vertex Layout (24 bytes) ----
		// Loc 0: R32G32B32A32_UINT (big-endian IEEE-754 float bits x, y, z, w)
		// Loc 2: R16G16B16A16_UINT (sparse! half u, half v, half aux0, half aux1)
		struct Rung0Vertex
		{
			uint32_t posBe[4];
			uint16_t attr2Half[4];
		};
		static_assert(sizeof(Rung0Vertex) == 24u);

		Rung0Vertex MakeRung0Vertex(float x, float y, float z, float u, float v, float aux0 = 1.0f, float aux1 = 1.0f) noexcept
		{
			Rung0Vertex out{};
			out.posBe[0] = FloatToBeU32(x);
			out.posBe[1] = FloatToBeU32(y);
			out.posBe[2] = FloatToBeU32(z);
			out.posBe[3] = FloatToBeU32(1.0f);
			out.attr2Half[0] = FloatToHalf(u);
			out.attr2Half[1] = FloatToHalf(v);
			out.attr2Half[2] = FloatToHalf(aux0);
			out.attr2Half[3] = FloatToHalf(aux1);
			return out;
		}

		// Appends a 6-vertex TRIANGLE_LIST quad.
		// cwWinding=true -> CW in Vulkan framebuffer coords (x right, y down), front-facing under CLOCKWISE.
		// cwWinding=false -> CCW in Vulkan framebuffer coords, back-facing under CLOCKWISE.
		void AppendRung0QuadList(
			std::vector<Rung0Vertex>& verts,
			float x0, float y0, float x1, float y1, float z,
			bool cwWinding)
		{
			const Rung0Vertex tl = MakeRung0Vertex(x0, y0, z, 0.0f, 0.0f);
			const Rung0Vertex tr = MakeRung0Vertex(x1, y0, z, 1.0f, 0.0f);
			const Rung0Vertex bl = MakeRung0Vertex(x0, y1, z, 0.0f, 1.0f);
			const Rung0Vertex br = MakeRung0Vertex(x1, y1, z, 1.0f, 1.0f);
			if (cwWinding)
			{
				verts.push_back(tl);
				verts.push_back(tr);
				verts.push_back(br);
				verts.push_back(tl);
				verts.push_back(br);
				verts.push_back(bl);
			}
			else
			{
				verts.push_back(tl);
				verts.push_back(br);
				verts.push_back(tr);
				verts.push_back(tl);
				verts.push_back(bl);
				verts.push_back(br);
			}
		}

		// Builds Rung 0 SPIR-V 1.3 Vertex Shader via LatteSpirv::SpirvBuilder:
		// - Decodes Loc 0 (uvec4) via endian byte-swap + OpBitcast to vec4
		// - Decodes sparse Loc 2 (uvec4) via GLSL.std.450 UnpackHalf2x16
		// - Applies Set 0 Binding 0 dynamic UBO scaleBias
		// - Emits sparse outputs Loc 1 (smooth), Loc 4 (unqualified in VS), Loc 7 (unqualified in VS)
		std::vector<uint32_t> BuildRung0VertexSpirv(bool useRoundingModeRte32)
		{
			using namespace LatteSpirv;
			SpirvBuilder spv;
			spv.SetExecutionModel(spv::ExecutionModelVertex);
			if (useRoundingModeRte32)
			{
				spv.AddCapability(spv::CapabilityRoundingModeRTE);
				spv.AddExtension("SPV_KHR_float_controls");
				spv.AddExecutionModeLiteral(spv::ExecutionModeRoundingModeRTE, 32u);
			}

			const SpvId tF32 = spv.TypeF32();
			const SpvId tI32 = spv.TypeI32();
			const SpvId tU32 = spv.TypeU32();
			const SpvId tVec2 = spv.TypeVec(tF32, 2);
			const SpvId tVec4 = spv.TypeVec(tF32, 4);
			const SpvId tUVec4 = spv.TypeVec(tU32, 4);

			// Set 0 Binding 0: uniform VsUbo { vec4 scaleBias; }
			const SpvId uboStruct = spv.TypeStruct({ tVec4 });
			spv.Decorate(uboStruct, spv::DecorationBlock);
			spv.MemberDecorateLiteral(uboStruct, 0, spv::DecorationOffset, 0);
			const SpvId uboVar = spv.AddGlobalVariable(uboStruct, spv::StorageClassUniform, false);
			spv.DecorateLiteral(uboVar, spv::DecorationDescriptorSet, 0);
			spv.DecorateLiteral(uboVar, spv::DecorationBinding, 0);

			// Inputs: Loc 0 (uvec4) and sparse Loc 2 (uvec4)
			const SpvId inPosBe = spv.AddGlobalVariable(tUVec4, spv::StorageClassInput, true);
			spv.DecorateLiteral(inPosBe, spv::DecorationLocation, 0);
			const SpvId inAttr2 = spv.AddGlobalVariable(tUVec4, spv::StorageClassInput, true);
			spv.DecorateLiteral(inAttr2, spv::DecorationLocation, 2);

			// gl_PerVertex output block
			const SpvId pvStruct = spv.TypeStruct({ tVec4 });
			spv.Decorate(pvStruct, spv::DecorationBlock);
			spv.MemberDecorateLiteral(pvStruct, 0, spv::DecorationBuiltIn, spv::BuiltInPosition);
			const SpvId varPerVertex = spv.AddGlobalVariable(pvStruct, spv::StorageClassOutput, true);

			// Sparse outputs (intentionally omit Flat / NoPerspective in VS to test
			// graphicsPipelineLibraryIndependentInterpolationDecoration against PS)
			const SpvId outLoc1 = spv.AddGlobalVariable(tVec4, spv::StorageClassOutput, true);
			spv.DecorateLiteral(outLoc1, spv::DecorationLocation, 1);
			const SpvId outLoc4 = spv.AddGlobalVariable(tVec4, spv::StorageClassOutput, true);
			spv.DecorateLiteral(outLoc4, spv::DecorationLocation, 4);
			const SpvId outLoc7 = spv.AddGlobalVariable(tVec4, spv::StorageClassOutput, true);
			spv.DecorateLiteral(outLoc7, spv::DecorationLocation, 7);

			const SpvId ptrUnifVec4 = spv.TypePointer(spv::StorageClassUniform, tVec4);
			const SpvId ptrOutVec4 = spv.TypePointer(spv::StorageClassOutput, tVec4);

			const SpvId cI0 = spv.ConstI32(0);
			const SpvId cF0 = spv.ConstF32(0.0f);
			const SpvId cF05 = spv.ConstF32(0.5f);
			const SpvId cF1 = spv.ConstF32(1.0f);
			const SpvId cU16 = spv.ConstU32(16u);
			const SpvId cUMask16 = spv.ConstU32(0xFFFFu);
			const SpvId cU8 = spv.ConstU32(8u);
			const SpvId cU24 = spv.ConstU32(24u);
			const SpvId cUFF = spv.ConstU32(0xFFu);
			const SpvId cUFF00 = spv.ConstU32(0xFF00u);
			const SpvId vU8 = spv.ConstComposite(tUVec4, { cU8, cU8, cU8, cU8 });
			const SpvId vU24 = spv.ConstComposite(tUVec4, { cU24, cU24, cU24, cU24 });
			const SpvId vUFF = spv.ConstComposite(tUVec4, { cUFF, cUFF, cUFF, cUFF });
			const SpvId vUFF00 = spv.ConstComposite(tUVec4, { cUFF00, cUFF00, cUFF00, cUFF00 });

			spv.BeginMainFunction();

			// Endian byte-swap uvec4 -> OpBitcast to vec4
			const SpvId rawPos = spv.EmitOpRes(spv::OpLoad, tUVec4, { inPosBe });
			const SpvId b0 = spv.EmitOpRes(spv::OpShiftLeftLogical, tUVec4,
				{ spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4, { rawPos, vUFF }), vU24 });
			const SpvId b1 = spv.EmitOpRes(spv::OpShiftLeftLogical, tUVec4,
				{ spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4, { rawPos, vUFF00 }), vU8 });
			const SpvId b2 = spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4,
				{ spv.EmitOpRes(spv::OpShiftRightLogical, tUVec4, { rawPos, vU8 }), vUFF00 });
			const SpvId b3 = spv.EmitOpRes(spv::OpShiftRightLogical, tUVec4, { rawPos, vU24 });
			const SpvId swapped = spv.EmitOpRes(spv::OpBitwiseOr, tUVec4, {
				spv.EmitOpRes(spv::OpBitwiseOr, tUVec4, { b0, b1 }),
				spv.EmitOpRes(spv::OpBitwiseOr, tUVec4, { b2, b3 })
			});
			const SpvId posF = spv.EmitOpRes(spv::OpBitcast, tVec4, { swapped });

			const SpvId ptrSb = spv.EmitOpRes(spv::OpAccessChain, ptrUnifVec4, { uboVar, cI0 });
			const SpvId sb = spv.EmitOpRes(spv::OpLoad, tVec4, { ptrSb });

			const SpvId posX = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { posF, 0u });
			const SpvId posY = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { posF, 1u });
			const SpvId posZ = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { posF, 2u });
			const SpvId sbX = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { sb, 0u });
			const SpvId sbY = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { sb, 1u });
			const SpvId sbZ = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { sb, 2u });
			const SpvId sbW = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { sb, 3u });

			const SpvId outX = spv.EmitOpRes(spv::OpFAdd, tF32, { spv.EmitOpRes(spv::OpFMul, tF32, { posX, sbX }), sbZ });
			const SpvId outY = spv.EmitOpRes(spv::OpFAdd, tF32, { spv.EmitOpRes(spv::OpFMul, tF32, { posY, sbY }), sbW });
			const SpvId clipPos = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { outX, outY, posZ, cF1 });
			const SpvId ptrPos = spv.EmitOpRes(spv::OpAccessChain, ptrOutVec4, { varPerVertex, cI0 });
			spv.EmitOp(spv::OpStore, { ptrPos, clipPos });

			// Decode sparse Loc 2 via UnpackHalf2x16
			const SpvId rawA2 = spv.EmitOpRes(spv::OpLoad, tUVec4, { inAttr2 });
			const SpvId a2x = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { rawA2, 0u });
			const SpvId a2y = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { rawA2, 1u });
			const SpvId a2z = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { rawA2, 2u });
			const SpvId a2w = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { rawA2, 3u });

			const SpvId pack01 = spv.EmitOpRes(spv::OpBitwiseOr, tU32, {
				spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { a2x, cUMask16 }),
				spv.EmitOpRes(spv::OpShiftLeftLogical, tU32, { a2y, cU16 })
			});
			const SpvId pack23 = spv.EmitOpRes(spv::OpBitwiseOr, tU32, {
				spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { a2z, cUMask16 }),
				spv.EmitOpRes(spv::OpShiftLeftLogical, tU32, { a2w, cU16 })
			});

			const SpvId uv = spv.EmitGlslExt(tVec2, GlslStd450::UnpackHalf2x16, { pack01 });
			const SpvId aux = spv.EmitGlslExt(tVec2, GlslStd450::UnpackHalf2x16, { pack23 });
			const SpvId uvX = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { uv, 0u });
			const SpvId uvY = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { uv, 1u });
			const SpvId auxX = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { aux, 0u });
			const SpvId auxY = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { aux, 1u });

			const SpvId v1 = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { uvX, uvY, cF0, cF1 });
			const SpvId v4 = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { uvX, uvY, auxX, cF1 });
			const SpvId v7 = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { auxX, auxY, cF05, cF1 });
			spv.EmitOp(spv::OpStore, { outLoc1, v1 });
			spv.EmitOp(spv::OpStore, { outLoc4, v4 });
			spv.EmitOp(spv::OpStore, { outLoc7, v7 });

			spv.EndMainFunction();
			return spv.Finish();
		}

		// Builds Rung 0 SPIR-V 1.3 Fragment Shader via LatteSpirv::SpirvBuilder:
		// - Sparse inputs: Loc 1 (smooth), Loc 4 (NoPerspective), Loc 7 (Flat)
		// - Set 1 Binding 0 dynamic UBO { vec4 params; vec4 mulColor; }
		// - Set 1 Binding 1 combined image sampler (2D, VK_IMAGE_LAYOUT_GENERAL)
		// - OpImageSampleImplicitLod in uniform control flow, structured OpKill on mode>1.5 && u<killThresh
		std::vector<uint32_t> BuildRung0FragmentSpirv(bool useRoundingModeRte32)
		{
			using namespace LatteSpirv;
			SpirvBuilder spv;
			spv.SetExecutionModel(spv::ExecutionModelFragment);
			spv.AddExecutionMode(spv::ExecutionModeOriginUpperLeft);
			if (useRoundingModeRte32)
			{
				spv.AddCapability(spv::CapabilityRoundingModeRTE);
				spv.AddExtension("SPV_KHR_float_controls");
				spv.AddExecutionModeLiteral(spv::ExecutionModeRoundingModeRTE, 32u);
			}

			const SpvId tF32 = spv.TypeF32();
			const SpvId tI32 = spv.TypeI32();
			const SpvId tBool = spv.TypeBool();
			const SpvId tVec2 = spv.TypeVec(tF32, 2);
			const SpvId tVec4 = spv.TypeVec(tF32, 4);
			const SpvId tBVec4 = spv.TypeVec(tBool, 4);

			// Set 1 Binding 0: uniform PsUbo { vec4 params; vec4 mulColor; }
			const SpvId uboStruct = spv.TypeStruct({ tVec4, tVec4 });
			spv.Decorate(uboStruct, spv::DecorationBlock);
			spv.MemberDecorateLiteral(uboStruct, 0, spv::DecorationOffset, 0);
			spv.MemberDecorateLiteral(uboStruct, 1, spv::DecorationOffset, 16);
			const SpvId uboVar = spv.AddGlobalVariable(uboStruct, spv::StorageClassUniform, false);
			spv.DecorateLiteral(uboVar, spv::DecorationDescriptorSet, 1);
			spv.DecorateLiteral(uboVar, spv::DecorationBinding, 0);

			// Set 1 Binding 1: sampler2D
			const SpvId imgT = spv.TypeImage(tF32, spv::Dim2D, 0, 0, 0, 1);
			const SpvId siT = spv.TypeSampledImage(imgT);
			const SpvId texVar = spv.AddGlobalVariable(siT, spv::StorageClassUniformConstant, false);
			spv.DecorateLiteral(texVar, spv::DecorationDescriptorSet, 1);
			spv.DecorateLiteral(texVar, spv::DecorationBinding, 1);

			// Sparse inputs with asymmetric interpolation qualifiers vs VS
			const SpvId inLoc1 = spv.AddGlobalVariable(tVec4, spv::StorageClassInput, true);
			spv.DecorateLiteral(inLoc1, spv::DecorationLocation, 1);
			const SpvId inLoc4 = spv.AddGlobalVariable(tVec4, spv::StorageClassInput, true);
			spv.DecorateLiteral(inLoc4, spv::DecorationLocation, 4);
			spv.Decorate(inLoc4, spv::DecorationNoPerspective);
			const SpvId inLoc7 = spv.AddGlobalVariable(tVec4, spv::StorageClassInput, true);
			spv.DecorateLiteral(inLoc7, spv::DecorationLocation, 7);
			spv.Decorate(inLoc7, spv::DecorationFlat);

			const SpvId outColor = spv.AddGlobalVariable(tVec4, spv::StorageClassOutput, true);
			spv.DecorateLiteral(outColor, spv::DecorationLocation, 0);

			const SpvId ptrUnifVec4 = spv.TypePointer(spv::StorageClassUniform, tVec4);
			const SpvId cI0 = spv.ConstI32(0);
			const SpvId cI1 = spv.ConstI32(1);
			const SpvId cF05 = spv.ConstF32(0.5f);
			const SpvId cF1 = spv.ConstF32(1.0f);
			const SpvId cF15 = spv.ConstF32(1.5f);

			spv.BeginMainFunction();

			const SpvId ptrParams = spv.EmitOpRes(spv::OpAccessChain, ptrUnifVec4, { uboVar, cI0 });
			const SpvId params = spv.EmitOpRes(spv::OpLoad, tVec4, { ptrParams });
			const SpvId ptrMul = spv.EmitOpRes(spv::OpAccessChain, ptrUnifVec4, { uboVar, cI1 });
			const SpvId mulCol = spv.EmitOpRes(spv::OpLoad, tVec4, { ptrMul });

			const SpvId v1 = spv.EmitOpRes(spv::OpLoad, tVec4, { inLoc1 });
			const SpvId v4 = spv.EmitOpRes(spv::OpLoad, tVec4, { inLoc4 });
			const SpvId v7 = spv.EmitOpRes(spv::OpLoad, tVec4, { inLoc7 });

			const SpvId uSmooth = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { v1, 0u });
			const SpvId vNoPersp = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { v4, 1u });
			const SpvId flatScale = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { v7, 0u });
			const SpvId uvCoord = spv.EmitOpRes(spv::OpCompositeConstruct, tVec2, { uSmooth, vNoPersp });

			// Sample in uniform control flow before OpKill branch.
			const SpvId sampledImg = spv.EmitOpRes(spv::OpLoad, siT, { texVar });
			const SpvId texSample = spv.EmitOpRes(spv::OpImageSampleImplicitLod, tVec4, { sampledImg, uvCoord });

			const SpvId tr = spv.EmitOpRes(spv::OpFMul, tF32, {
				spv.EmitOpRes(spv::OpFMul, tF32, { spv.EmitOpRes(spv::OpCompositeExtract, tF32, { texSample, 0u }), flatScale }),
				spv.EmitOpRes(spv::OpCompositeExtract, tF32, { mulCol, 0u })
			});
			const SpvId tg = spv.EmitOpRes(spv::OpFMul, tF32, {
				spv.EmitOpRes(spv::OpFMul, tF32, { spv.EmitOpRes(spv::OpCompositeExtract, tF32, { texSample, 1u }), flatScale }),
				spv.EmitOpRes(spv::OpCompositeExtract, tF32, { mulCol, 1u })
			});
			const SpvId tb = spv.EmitOpRes(spv::OpFMul, tF32, {
				spv.EmitOpRes(spv::OpFMul, tF32, { spv.EmitOpRes(spv::OpCompositeExtract, tF32, { texSample, 2u }), flatScale }),
				spv.EmitOpRes(spv::OpCompositeExtract, tF32, { mulCol, 2u })
			});
			const SpvId texColor = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { tr, tg, tb, cF1 });

			const SpvId modeVal = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { params, 0u });
			const SpvId killThresh = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { params, 1u });

			const SpvId isKillMode = spv.EmitOpRes(spv::OpFOrdGreaterThan, tBool, { modeVal, cF15 });
			const SpvId uBelow = spv.EmitOpRes(spv::OpFOrdLessThan, tBool, { uSmooth, killThresh });
			const SpvId doKill = spv.EmitOpRes(spv::OpLogicalAnd, tBool, { isKillMode, uBelow });

			const SpvId killLabel = spv.AllocId();
			const SpvId mergeLabel = spv.AllocId();
			spv.EmitSelectionMerge(mergeLabel);
			spv.EmitBranchConditional(doKill, killLabel, mergeLabel);
			spv.EmitLabel(killLabel);
			spv.EmitKill();
			spv.EmitLabel(mergeLabel);

			const SpvId isTexMode = spv.EmitOpRes(spv::OpFOrdLessThan, tBool, { modeVal, cF05 });
			const SpvId selMask = spv.EmitOpRes(spv::OpCompositeConstruct, tBVec4, { isTexMode, isTexMode, isTexMode, isTexMode });
			const SpvId finalColor = spv.EmitOpRes(spv::OpSelect, tVec4, { selMask, texColor, mulCol });
			spv.EmitOp(spv::OpStore, { outColor, finalColor });

			spv.EndMainFunction();
			return spv.Finish();
		}

		// ---- Rung 1 Typed Float Vertex Layout (16 bytes) & SPIR-V 1.0 Shaders ----
		struct Rung1Vertex
		{
			float x, y, u, v;
		};
		static_assert(sizeof(Rung1Vertex) == 16u);

		void AppendRung1QuadList(
			std::vector<Rung1Vertex>& verts,
			float x0, float y0, float x1, float y1)
		{
			verts.push_back({ x0, y0, 0.0f, 0.0f });
			verts.push_back({ x1, y0, 1.0f, 0.0f });
			verts.push_back({ x1, y1, 1.0f, 1.0f });
			verts.push_back({ x0, y0, 0.0f, 0.0f });
			verts.push_back({ x1, y1, 1.0f, 1.0f });
			verts.push_back({ x0, y1, 0.0f, 1.0f });
		}

		std::vector<uint32_t> BuildRung1VertexSpirv10()
		{
			using namespace LatteSpirv;
			SpirvBuilder spv;
			spv.SetExecutionModel(spv::ExecutionModelVertex);

			const SpvId tF32 = spv.TypeF32();
			const SpvId tI32 = spv.TypeI32();
			const SpvId tVec2 = spv.TypeVec(tF32, 2);
			const SpvId tVec4 = spv.TypeVec(tF32, 4);

			const SpvId uboStruct = spv.TypeStruct({ tVec4 });
			spv.Decorate(uboStruct, spv::DecorationBlock);
			spv.MemberDecorateLiteral(uboStruct, 0, spv::DecorationOffset, 0);
			const SpvId uboVar = spv.AddGlobalVariable(uboStruct, spv::StorageClassUniform, false);
			spv.DecorateLiteral(uboVar, spv::DecorationDescriptorSet, 0);
			spv.DecorateLiteral(uboVar, spv::DecorationBinding, 0);

			const SpvId inPos = spv.AddGlobalVariable(tVec2, spv::StorageClassInput, true);
			spv.DecorateLiteral(inPos, spv::DecorationLocation, 0);
			const SpvId inUv = spv.AddGlobalVariable(tVec2, spv::StorageClassInput, true);
			spv.DecorateLiteral(inUv, spv::DecorationLocation, 1);

			const SpvId pvStruct = spv.TypeStruct({ tVec4 });
			spv.Decorate(pvStruct, spv::DecorationBlock);
			spv.MemberDecorateLiteral(pvStruct, 0, spv::DecorationBuiltIn, spv::BuiltInPosition);
			const SpvId varPerVertex = spv.AddGlobalVariable(pvStruct, spv::StorageClassOutput, true);

			const SpvId outUv = spv.AddGlobalVariable(tVec2, spv::StorageClassOutput, true);
			spv.DecorateLiteral(outUv, spv::DecorationLocation, 0);

			const SpvId ptrUnifVec4 = spv.TypePointer(spv::StorageClassUniform, tVec4);
			const SpvId ptrOutVec4 = spv.TypePointer(spv::StorageClassOutput, tVec4);
			const SpvId cI0 = spv.ConstI32(0);
			const SpvId cF0 = spv.ConstF32(0.0f);
			const SpvId cF1 = spv.ConstF32(1.0f);

			spv.BeginMainFunction();
			const SpvId pos = spv.EmitOpRes(spv::OpLoad, tVec2, { inPos });
			const SpvId uv = spv.EmitOpRes(spv::OpLoad, tVec2, { inUv });
			const SpvId sb = spv.EmitOpRes(spv::OpLoad, tVec4, { spv.EmitOpRes(spv::OpAccessChain, ptrUnifVec4, { uboVar, cI0 }) });

			const SpvId px = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { pos, 0u });
			const SpvId py = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { pos, 1u });
			const SpvId outX = spv.EmitOpRes(spv::OpFAdd, tF32, {
				spv.EmitOpRes(spv::OpFMul, tF32, { px, spv.EmitOpRes(spv::OpCompositeExtract, tF32, { sb, 0u }) }),
				spv.EmitOpRes(spv::OpCompositeExtract, tF32, { sb, 2u })
			});
			const SpvId outY = spv.EmitOpRes(spv::OpFAdd, tF32, {
				spv.EmitOpRes(spv::OpFMul, tF32, { py, spv.EmitOpRes(spv::OpCompositeExtract, tF32, { sb, 1u }) }),
				spv.EmitOpRes(spv::OpCompositeExtract, tF32, { sb, 3u })
			});
			const SpvId clip = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { outX, outY, cF0, cF1 });
			spv.EmitOp(spv::OpStore, { spv.EmitOpRes(spv::OpAccessChain, ptrOutVec4, { varPerVertex, cI0 }), clip });
			spv.EmitOp(spv::OpStore, { outUv, uv });
			spv.EndMainFunction();

			std::vector<uint32_t> words = spv.Finish();
			if (words.size() >= 2u)
				words[1] = 0x00010000u; // SPIR-V 1.0
			return words;
		}

		std::vector<uint32_t> BuildRung1FragmentSpirv10()
		{
			using namespace LatteSpirv;
			SpirvBuilder spv;
			spv.SetExecutionModel(spv::ExecutionModelFragment);
			spv.AddExecutionMode(spv::ExecutionModeOriginUpperLeft);

			const SpvId tF32 = spv.TypeF32();
			const SpvId tI32 = spv.TypeI32();
			const SpvId tVec2 = spv.TypeVec(tF32, 2);
			const SpvId tVec4 = spv.TypeVec(tF32, 4);

			const SpvId uboStruct = spv.TypeStruct({ tVec4 });
			spv.Decorate(uboStruct, spv::DecorationBlock);
			spv.MemberDecorateLiteral(uboStruct, 0, spv::DecorationOffset, 0);
			const SpvId uboVar = spv.AddGlobalVariable(uboStruct, spv::StorageClassUniform, false);
			spv.DecorateLiteral(uboVar, spv::DecorationDescriptorSet, 1);
			spv.DecorateLiteral(uboVar, spv::DecorationBinding, 0);

			const SpvId imgT = spv.TypeImage(tF32, spv::Dim2D, 0, 0, 0, 1);
			const SpvId siT = spv.TypeSampledImage(imgT);
			const SpvId texVar = spv.AddGlobalVariable(siT, spv::StorageClassUniformConstant, false);
			spv.DecorateLiteral(texVar, spv::DecorationDescriptorSet, 1);
			spv.DecorateLiteral(texVar, spv::DecorationBinding, 1);

			const SpvId inUv = spv.AddGlobalVariable(tVec2, spv::StorageClassInput, true);
			spv.DecorateLiteral(inUv, spv::DecorationLocation, 0);
			const SpvId outColor = spv.AddGlobalVariable(tVec4, spv::StorageClassOutput, true);
			spv.DecorateLiteral(outColor, spv::DecorationLocation, 0);

			const SpvId ptrUnifVec4 = spv.TypePointer(spv::StorageClassUniform, tVec4);
			const SpvId cI0 = spv.ConstI32(0);

			spv.BeginMainFunction();
			const SpvId uv = spv.EmitOpRes(spv::OpLoad, tVec2, { inUv });
			const SpvId tint = spv.EmitOpRes(spv::OpLoad, tVec4, { spv.EmitOpRes(spv::OpAccessChain, ptrUnifVec4, { uboVar, cI0 }) });
			const SpvId sampled = spv.EmitOpRes(spv::OpImageSampleImplicitLod, tVec4, { spv.EmitOpRes(spv::OpLoad, siT, { texVar }), uv });
			const SpvId col = spv.EmitOpRes(spv::OpFMul, tVec4, { sampled, tint });
			spv.EmitOp(spv::OpStore, { outColor, col });
			spv.EndMainFunction();

			std::vector<uint32_t> words = spv.Finish();
			if (words.size() >= 2u)
				words[1] = 0x00010000u; // SPIR-V 1.0
			return words;
		}

		struct ScopedProbeResources
		{
			VkDevice dev = VK_NULL_HANDLE;
			VkFence fence = VK_NULL_HANDLE;
			VkCommandPool cmdPool = VK_NULL_HANDLE;
			VkFramebuffer framebuffer = VK_NULL_HANDLE;
			VkRenderPass renderPass = VK_NULL_HANDLE;
			std::vector<VkPipeline> pipelines;
			std::vector<VkPipelineLayout> pipelineLayouts;
			std::vector<VkShaderModule> shaderModules;
			VkDescriptorPool descPool = VK_NULL_HANDLE;
			std::vector<VkDescriptorSetLayout> dsls;
			VkSampler sampler = VK_NULL_HANDLE;
			std::vector<VkImageView> imageViews;
			std::vector<VkImage> images;
			std::vector<VkDeviceMemory> imageMemories;
			VkBuffer hostBuffer = VK_NULL_HANDLE;
			VkDeviceMemory hostMemory = VK_NULL_HANDLE;
			void* hostMapped = nullptr;

			~ScopedProbeResources()
			{
				if (dev == VK_NULL_HANDLE)
					return;
				if (fence != VK_NULL_HANDLE)
					vkDestroyFence(dev, fence, nullptr);
				if (cmdPool != VK_NULL_HANDLE)
					vkDestroyCommandPool(dev, cmdPool, nullptr);
				if (framebuffer != VK_NULL_HANDLE)
					vkDestroyFramebuffer(dev, framebuffer, nullptr);
				if (renderPass != VK_NULL_HANDLE)
					vkDestroyRenderPass(dev, renderPass, nullptr);
				for (VkPipeline p : pipelines)
					if (p != VK_NULL_HANDLE) vkDestroyPipeline(dev, p, nullptr);
				for (VkPipelineLayout pl : pipelineLayouts)
					if (pl != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, pl, nullptr);
				for (VkShaderModule sm : shaderModules)
					if (sm != VK_NULL_HANDLE) vkDestroyShaderModule(dev, sm, nullptr);
				if (descPool != VK_NULL_HANDLE)
					vkDestroyDescriptorPool(dev, descPool, nullptr);
				for (VkDescriptorSetLayout dsl : dsls)
					if (dsl != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
				if (sampler != VK_NULL_HANDLE)
					vkDestroySampler(dev, sampler, nullptr);
				for (VkImageView iv : imageViews)
					if (iv != VK_NULL_HANDLE) vkDestroyImageView(dev, iv, nullptr);
				for (VkImage img : images)
					if (img != VK_NULL_HANDLE) vkDestroyImage(dev, img, nullptr);
				for (VkDeviceMemory mem : imageMemories)
					if (mem != VK_NULL_HANDLE) vkFreeMemory(dev, mem, nullptr);
				if (hostMapped != nullptr && hostMemory != VK_NULL_HANDLE)
					vkUnmapMemory(dev, hostMemory);
				if (hostBuffer != VK_NULL_HANDLE)
					vkDestroyBuffer(dev, hostBuffer, nullptr);
				if (hostMemory != VK_NULL_HANDLE)
					vkFreeMemory(dev, hostMemory, nullptr);
			}
		};

		bool CreateProbeImage2D(
			const ProbeDeviceContext& ctx,
			const VkPhysicalDeviceMemoryProperties& memProps,
			ScopedProbeResources& res,
			uint32_t width,
			uint32_t height,
			VkFormat format,
			VkImageUsageFlags usage,
			VkImageAspectFlags aspectMask,
			VkImage& outImage,
			VkImageView& outView)
		{
			VkImageCreateInfo ici{};
			ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
			ici.imageType = VK_IMAGE_TYPE_2D;
			ici.format = format;
			ici.extent = { width, height, 1u };
			ici.mipLevels = 1u;
			ici.arrayLayers = 1u;
			ici.samples = VK_SAMPLE_COUNT_1_BIT;
			ici.tiling = VK_IMAGE_TILING_OPTIMAL;
			ici.usage = usage;
			ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

			if (vkCreateImage(ctx.logicalDevice, &ici, nullptr, &outImage) != VK_SUCCESS)
				return false;
			res.images.push_back(outImage);

			VkMemoryRequirements req{};
			vkGetImageMemoryRequirements(ctx.logicalDevice, outImage, &req);
			VkMemoryPropertyFlags chosenFlags = 0u;
			const uint32_t memType = FindMemoryTypeIndex(
				memProps, req.memoryTypeBits, 0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, chosenFlags);
			if (memType == UINT32_MAX)
				return false;

			VkMemoryAllocateInfo mai{};
			mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
			mai.allocationSize = req.size;
			mai.memoryTypeIndex = memType;
			VkDeviceMemory mem = VK_NULL_HANDLE;
			if (vkAllocateMemory(ctx.logicalDevice, &mai, nullptr, &mem) != VK_SUCCESS)
				return false;
			res.imageMemories.push_back(mem);

			if (vkBindImageMemory(ctx.logicalDevice, outImage, mem, 0u) != VK_SUCCESS)
				return false;

			VkImageViewCreateInfo ivci{};
			ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			ivci.image = outImage;
			ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
			ivci.format = format;
			ivci.subresourceRange.aspectMask = aspectMask;
			ivci.subresourceRange.baseMipLevel = 0u;
			ivci.subresourceRange.levelCount = 1u;
			ivci.subresourceRange.baseArrayLayer = 0u;
			ivci.subresourceRange.layerCount = 1u;
			if (vkCreateImageView(ctx.logicalDevice, &ivci, nullptr, &outView) != VK_SUCCESS)
				return false;
			res.imageViews.push_back(outView);
			return true;
		}

		bool CreateProbeHostBuffer(
			const ProbeDeviceContext& ctx,
			const VkPhysicalDeviceMemoryProperties& memProps,
			ScopedProbeResources& res,
			VkDeviceSize size,
			bool& outHostCoherent)
		{
			VkBufferCreateInfo bci{};
			bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
			bci.size = size;
			bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
				VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
				VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
				VK_BUFFER_USAGE_TRANSFER_DST_BIT;
			bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

			if (vkCreateBuffer(ctx.logicalDevice, &bci, nullptr, &res.hostBuffer) != VK_SUCCESS)
				return false;

			VkMemoryRequirements req{};
			vkGetBufferMemoryRequirements(ctx.logicalDevice, res.hostBuffer, &req);
			VkMemoryPropertyFlags chosenFlags = 0u;
			const uint32_t memType = FindMemoryTypeIndex(
				memProps,
				req.memoryTypeBits,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
				VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				chosenFlags);
			if (memType == UINT32_MAX)
				return false;
			outHostCoherent = (chosenFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u;

			VkMemoryAllocateInfo mai{};
			mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
			mai.allocationSize = req.size;
			mai.memoryTypeIndex = memType;
			if (vkAllocateMemory(ctx.logicalDevice, &mai, nullptr, &res.hostMemory) != VK_SUCCESS)
				return false;
			if (vkBindBufferMemory(ctx.logicalDevice, res.hostBuffer, res.hostMemory, 0u) != VK_SUCCESS)
				return false;
			if (vkMapMemory(ctx.logicalDevice, res.hostMemory, 0u, VK_WHOLE_SIZE, 0u, &res.hostMapped) != VK_SUCCESS ||
				res.hostMapped == nullptr)
			{
				return false;
			}
			std::memset(res.hostMapped, 0, static_cast<size_t>(size));
			return true;
		}

		bool PathsEquivalent(const std::filesystem::path& a, const std::filesystem::path& b)
		{
			if (a.empty() || b.empty())
				return false;
			std::error_code ec;
			if (std::filesystem::equivalent(a, b, ec) && !ec)
				return true;
			return a.lexically_normal() == b.lexically_normal();
		}

		std::string FormatPixelMismatchDetail(const PixelCheckResult& check)
		{
			char buf[160]{};
			std::snprintf(
				buf,
				sizeof(buf),
				"%s at (%u,%u): expected=(%u,%u,%u,%u) actual=(%u,%u,%u,%u)",
				FallbackReasonToString(check.failureReason),
				check.failX,
				check.failY,
				check.expectedRgba[0], check.expectedRgba[1], check.expectedRgba[2], check.expectedRgba[3],
				check.actualRgba[0], check.actualRgba[1], check.actualRgba[2], check.actualRgba[3]);
			return std::string(buf);
		}
	} // namespace

	int64_t CurrentEpochMs() noexcept
	{
		return static_cast<int64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::system_clock::now().time_since_epoch()).count());
	}

	std::filesystem::path ResolveProbeCachePath()
	{
		return ActiveSettings::GetUserDataPath("vk_shader_probe_cache.json");
	}

	std::filesystem::path ResolveUserSidecarPath()
	{
		return ActiveSettings::GetUserDataPath("gpu-shader-fallback.json");
	}

	std::filesystem::path ResolveOnlineDirSidecarPath()
	{
		if (auto fg = ReadEnvVar("FORGLORY_ONLINE_DIR"); fg && !fg->empty())
			return std::filesystem::path(*fg) / "gpu-shader-fallback.json";
		if (auto sm = ReadEnvVar("SM4SHNET_ONLINE_DIR"); sm && !sm->empty())
			return std::filesystem::path(*sm) / "gpu-shader-fallback.json";
		if (auto cliDir = LaunchSettings::GetBrawlOnlineDir(); cliDir.has_value() && !cliDir->empty())
			return (*cliDir) / "gpu-shader-fallback.json";
		return {};
	}

	ProbeCache LoadProbeCacheFromDisk(const std::filesystem::path& path)
	{
		if (path.empty())
			return {};
		std::error_code ec;
		if (!std::filesystem::exists(path, ec) || ec)
			return {};
		const auto fileSize = std::filesystem::file_size(path, ec);
		if (ec || fileSize == 0u || fileSize > kMaxCacheFileBytes)
			return {};

		std::ifstream ifs(path, std::ios::in | std::ios::binary);
		if (!ifs.is_open())
			return {};
		std::string data(static_cast<size_t>(fileSize), '\0');
		ifs.read(data.data(), static_cast<std::streamsize>(data.size()));
		if (!ifs && !ifs.eof())
			return {};
		data.resize(static_cast<size_t>(ifs.gcount()));
		return ParseProbeCacheJson(data);
	}

	bool WriteFileAtomicFlushed(const std::filesystem::path& path, const std::string& content)
	{
		if (path.empty())
			return false;
		std::error_code ec;
		if (path.has_parent_path())
			std::filesystem::create_directories(path.parent_path(), ec);

#ifdef _WIN32
		const DWORD pid = GetCurrentProcessId();
		std::filesystem::path tmpPath = path;
		tmpPath += ".tmp." + std::to_string(pid);

		HANDLE hFile = CreateFileW(
			tmpPath.c_str(),
			GENERIC_WRITE,
			0,
			nullptr,
			CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
			nullptr);
		if (hFile == INVALID_HANDLE_VALUE)
			return false;

		const char* ptr = content.data();
		size_t remaining = content.size();
		bool ok = true;
		while (remaining > 0u)
		{
			const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 20u));
			DWORD written = 0u;
			if (!WriteFile(hFile, ptr, chunk, &written, nullptr) || written == 0u)
			{
				ok = false;
				break;
			}
			ptr += written;
			remaining -= written;
		}
		if (ok)
			ok = (FlushFileBuffers(hFile) != FALSE);
		CloseHandle(hFile);

		if (!ok)
		{
			DeleteFileW(tmpPath.c_str());
			return false;
		}
		if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			DeleteFileW(tmpPath.c_str());
			return false;
		}
		return true;
#else
		const long pid = static_cast<long>(getpid());
		std::filesystem::path tmpPath = path;
		tmpPath += ".tmp." + std::to_string(pid);

		const int fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0)
			return false;

		const char* ptr = content.data();
		size_t remaining = content.size();
		bool ok = true;
		while (remaining > 0u)
		{
			const ssize_t n = ::write(fd, ptr, remaining);
			if (n <= 0)
			{
				ok = false;
				break;
			}
			ptr += n;
			remaining -= static_cast<size_t>(n);
		}
		if (ok)
			ok = (::fsync(fd) == 0);
		::close(fd);

		if (!ok)
		{
			::unlink(tmpPath.c_str());
			return false;
		}
		if (::rename(tmpPath.c_str(), path.c_str()) != 0)
		{
			::unlink(tmpPath.c_str());
			return false;
		}
		return true;
#endif
	}

	void WriteGpuShaderFallbackSidecars(
		const std::filesystem::path& userDataSidecarPath,
		const std::filesystem::path& onlineDirSidecarPath,
		const GpuShaderFallbackSidecar& sidecar)
	{
		const std::string json = BuildGpuShaderFallbackSidecarJson(sidecar);
		if (!userDataSidecarPath.empty())
			(void)WriteFileAtomicFlushed(userDataSidecarPath, json);
		if (!onlineDirSidecarPath.empty() && !PathsEquivalent(userDataSidecarPath, onlineDirSidecarPath))
			(void)WriteFileAtomicFlushed(onlineDirSidecarPath, json);
	}

	SingleRungOutcome RunRung0StatelessGplSpirvProbe(
		const ProbeDeviceContext& ctx,
		FallbackReason injectedFailure)
	{
		const auto tStart = std::chrono::steady_clock::now();
		SingleRungOutcome out{};
		auto finish = [&](bool passed, FallbackReason reason, bool recreate, std::string detail) -> SingleRungOutcome {
			out.passed = passed;
			out.failureReason = reason;
			out.needsDeviceRecreate = recreate || ReasonRequiresDeviceRecreate(reason);
			out.elapsedUs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - tStart).count());
			out.detail = std::move(detail);
			return out;
		};

		if (injectedFailure != FallbackReason::None)
		{
			return finish(
				false,
				injectedFailure,
				ReasonRequiresDeviceRecreate(injectedFailure),
				std::string("injected_fault:") + FallbackReasonToString(injectedFailure));
		}

		if (ctx.physicalDevice == VK_NULL_HANDLE || ctx.logicalDevice == VK_NULL_HANDLE || ctx.graphicsQueue == VK_NULL_HANDLE)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "null Vulkan handles");

		if (!HasRequiredStatelessEntryPoints())
			return finish(false, FallbackReason::MissingEntryPoints, false, "missing dynamic_rendering or EDS1/2 entry points");

		const VkFormat depthStencilFormat = ChooseDepthStencilFormat(ctx.physicalDevice);
		if (depthStencilFormat == VK_FORMAT_UNDEFINED)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "no supported depth-stencil format");

		ScopedProbeResources res{};
		res.dev = ctx.logicalDevice;

		VkPhysicalDeviceMemoryProperties memProps{};
		vkGetPhysicalDeviceMemoryProperties(ctx.physicalDevice, &memProps);

		const VkDeviceSize uboAlign = AlignUp(
			std::max<VkDeviceSize>(256u, std::max(ctx.minUniformBufferOffsetAlignment, ctx.nonCoherentAtomSize)),
			256u);
		const VkDeviceSize vertexSliceOffset = 0u;
		const VkDeviceSize actualVsUboOffset = uboAlign * 4u;   // >= 1024 B vertex budget (40 * 24 B = 960 B)
		const VkDeviceSize psUboBaseOffset = actualVsUboOffset + uboAlign * 2u; // offset 0 poison + offset 1*uboAlign valid
		const VkDeviceSize texStagingOffset = psUboBaseOffset + uboAlign * 7u;  // offset 0 poison + 6 valid slots
		const VkDeviceSize readbackOffset = texStagingOffset + uboAlign;
		const VkDeviceSize readbackAlignedSize = AlignUp(kProbeReadbackBytes, uboAlign);
		const VkDeviceSize totalBufferSize = readbackOffset + readbackAlignedSize;

		bool hostCoherent = false;
		if (!CreateProbeHostBuffer(ctx, memProps, res, totalBufferSize, hostCoherent))
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create host buffer");

		// Build vertices:
		// Q0: [0..7, 0..7] -> [-1, 0] x [-1, 0], z=0.5 (6 verts, CW)
		// Q1 Draw 1: Green z=0.3 CW (6 verts)
		// Q1 Draw 2: Red z=0.7 CW (6 verts, rejected by depth)
		// Q1 Draw 3: Red z=0.1 CCW (6 verts, back-face culled)
		// Q1 Draw 4: Red z=0.05 CW (6 verts, discarded by rasterizerDiscardEnable)
		// Q2: [0..7, 8..15] -> [-1, 0] x [0, 1], z=0.5 (4 verts, TRIANGLE_STRIP)
		// Q3: [8..15, 8..15] -> [0, 1] x [0, 1], z=0.5 (6 verts, CW)
		std::vector<Rung0Vertex> verts;
		verts.reserve(40u);
		const uint32_t q0First = static_cast<uint32_t>(verts.size());
		AppendRung0QuadList(verts, -1.0f, -1.0f, 0.0f, 0.0f, 0.5f, true);
		const uint32_t q1GreenFirst = static_cast<uint32_t>(verts.size());
		AppendRung0QuadList(verts, 0.0f, -1.0f, 1.0f, 0.0f, 0.3f, true);
		const uint32_t q1DepthRejFirst = static_cast<uint32_t>(verts.size());
		AppendRung0QuadList(verts, 0.0f, -1.0f, 1.0f, 0.0f, 0.7f, true);
		const uint32_t q1BackfaceFirst = static_cast<uint32_t>(verts.size());
		AppendRung0QuadList(verts, 0.0f, -1.0f, 1.0f, 0.0f, 0.1f, false);
		const uint32_t q1DiscardFirst = static_cast<uint32_t>(verts.size());
		AppendRung0QuadList(verts, 0.0f, -1.0f, 1.0f, 0.0f, 0.05f, true);
		const uint32_t q2StripFirst = static_cast<uint32_t>(verts.size());
		verts.push_back(MakeRung0Vertex(-1.0f, 0.0f, 0.5f, 0.0f, 0.0f));
		verts.push_back(MakeRung0Vertex(0.0f, 0.0f, 0.5f, 1.0f, 0.0f));
		verts.push_back(MakeRung0Vertex(-1.0f, 1.0f, 0.5f, 0.0f, 1.0f));
		verts.push_back(MakeRung0Vertex(0.0f, 1.0f, 0.5f, 1.0f, 1.0f));
		const uint32_t q3BlendFirst = static_cast<uint32_t>(verts.size());
		AppendRung0QuadList(verts, 0.0f, 0.0f, 1.0f, 1.0f, 0.5f, true);

		uint8_t* hostPtr = static_cast<uint8_t*>(res.hostMapped);
		std::memcpy(hostPtr + vertexSliceOffset, verts.data(), verts.size() * sizeof(Rung0Vertex));

		// Populate Set 0 UBO: slot 0 = poison, slot 1 = valid identity scaleBias
		struct VsUboData { float scaleBias[4]; };
		const VsUboData vsPoison = {{ 0.0f, 0.0f, 99.0f, 99.0f }};
		const VsUboData vsValid = {{ 1.0f, 1.0f, 0.0f, 0.0f }};
		std::memcpy(hostPtr + actualVsUboOffset, &vsPoison, sizeof(vsPoison));
		std::memcpy(hostPtr + actualVsUboOffset + uboAlign, &vsValid, sizeof(vsValid));

		// Populate Set 1 UBO: slot 0 = poison, slots 1..6 = Q0..Q3 draws
		struct PsUboData { float params[4]; float mulColor[4]; };
		auto writePsSlot = [&](uint32_t slotIdx, float mode, float killThresh, float r, float g, float b, float a) {
			PsUboData d{};
			d.params[0] = mode;
			d.params[1] = killThresh;
			d.mulColor[0] = r;
			d.mulColor[1] = g;
			d.mulColor[2] = b;
			d.mulColor[3] = a;
			std::memcpy(hostPtr + psUboBaseOffset + static_cast<VkDeviceSize>(slotIdx) * uboAlign, &d, sizeof(d));
		};
		writePsSlot(0u, 99.0f, 99.0f, 0.0f, 0.0f, 0.0f, 0.0f); // poison at dynamic offset 0
		writePsSlot(1u, 0.0f, -1.0f, 1.0f, 1.0f, 1.0f, 1.0f);  // Q0 textured + varyings
		writePsSlot(2u, 1.0f, -1.0f, kQ1GreenRgba[0] / 255.0f, kQ1GreenRgba[1] / 255.0f, kQ1GreenRgba[2] / 255.0f, 1.0f);
		writePsSlot(3u, 1.0f, -1.0f, kQuadRedRgba[0] / 255.0f, kQuadRedRgba[1] / 255.0f, kQuadRedRgba[2] / 255.0f, 1.0f);
		writePsSlot(4u, 2.0f, 0.5f, 0.15f, 0.15f, 0.15f, 1.0f); // Q2 OpKill u < 0.5 + stencil write
		writePsSlot(5u, 1.0f, -1.0f, kQ2CyanRgba[0] / 255.0f, kQ2CyanRgba[1] / 255.0f, kQ2CyanRgba[2] / 255.0f, 1.0f);
		writePsSlot(6u, 1.0f, -1.0f, kQ3SrcRgba[0] / 255.0f, kQ3SrcRgba[1] / 255.0f, kQ3SrcRgba[2] / 255.0f, 1.0f);

		// Populate 4x4 4-quadrant texture staging data
		const auto texData = BuildFourQuadrantTexture4x4();
		std::memcpy(hostPtr + texStagingOffset, texData.data(), texData.size());

		if (!hostCoherent)
		{
			VkMappedMemoryRange range{};
			range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
			range.memory = res.hostMemory;
			range.offset = 0u;
			range.size = VK_WHOLE_SIZE;
			vkFlushMappedMemoryRanges(ctx.logicalDevice, 1u, &range);
		}

		// Create 16x16 color RT, 16x16 depth/stencil RT, and 4x4 sampled texture
		VkImage colorImg = VK_NULL_HANDLE, depthImg = VK_NULL_HANDLE, texImg = VK_NULL_HANDLE;
		VkImageView colorView = VK_NULL_HANDLE, depthView = VK_NULL_HANDLE, texView = VK_NULL_HANDLE;
		if (!CreateProbeImage2D(ctx, memProps, res, kProbeWidth, kProbeHeight,
				VK_FORMAT_R8G8B8A8_UNORM,
				VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
				VK_IMAGE_ASPECT_COLOR_BIT, colorImg, colorView) ||
			!CreateProbeImage2D(ctx, memProps, res, kProbeWidth, kProbeHeight,
				depthStencilFormat,
				VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
				VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, depthImg, depthView) ||
			!CreateProbeImage2D(ctx, memProps, res, 4u, 4u,
				VK_FORMAT_R8G8B8A8_UNORM,
				VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				VK_IMAGE_ASPECT_COLOR_BIT, texImg, texView))
		{
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create probe images");
		}

		VkSamplerCreateInfo sci{};
		sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		sci.magFilter = VK_FILTER_NEAREST;
		sci.minFilter = VK_FILTER_NEAREST;
		sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.maxLod = 0.0f;
		if (vkCreateSampler(ctx.logicalDevice, &sci, nullptr, &res.sampler) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create sampler");

		// Descriptor set layouts & sparse INDEPENDENT_SETS pipeline layouts
		VkDescriptorSetLayoutBinding vsBind{};
		vsBind.binding = 0u;
		vsBind.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		vsBind.descriptorCount = 1u;
		vsBind.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

		VkDescriptorSetLayoutCreateInfo vsDslCi{};
		vsDslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		vsDslCi.bindingCount = 1u;
		vsDslCi.pBindings = &vsBind;
		VkDescriptorSetLayout vsDsl = VK_NULL_HANDLE;
		if (vkCreateDescriptorSetLayout(ctx.logicalDevice, &vsDslCi, nullptr, &vsDsl) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create VS DSL");
		res.dsls.push_back(vsDsl);

		VkDescriptorSetLayoutBinding psBinds[2]{};
		psBinds[0].binding = 0u;
		psBinds[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		psBinds[0].descriptorCount = 1u;
		psBinds[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		psBinds[1].binding = 1u;
		psBinds[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		psBinds[1].descriptorCount = 1u;
		psBinds[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

		VkDescriptorSetLayoutCreateInfo psDslCi{};
		psDslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		psDslCi.bindingCount = 2u;
		psDslCi.pBindings = psBinds;
		VkDescriptorSetLayout psDsl = VK_NULL_HANDLE;
		if (vkCreateDescriptorSetLayout(ctx.logicalDevice, &psDslCi, nullptr, &psDsl) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create PS DSL");
		res.dsls.push_back(psDsl);

		auto createSparseLayout = [&](VkDescriptorSetLayout s0, VkDescriptorSetLayout s1, VkPipelineLayout& outLayout) -> VkResult {
			VkDescriptorSetLayout sets[2] = { s0, s1 };
			VkPipelineLayoutCreateInfo plCi{};
			plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
			plCi.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
			plCi.setLayoutCount = 2u;
			plCi.pSetLayouts = sets;
			VkResult r = vkCreatePipelineLayout(ctx.logicalDevice, &plCi, nullptr, &outLayout);
			if (r == VK_SUCCESS)
				res.pipelineLayouts.push_back(outLayout);
			return r;
		};

		VkPipelineLayout vsStageLayout = VK_NULL_HANDLE;
		VkPipelineLayout psStageLayout = VK_NULL_HANDLE;
		VkPipelineLayout linkedLayout = VK_NULL_HANDLE;
		if (createSparseLayout(vsDsl, VK_NULL_HANDLE, vsStageLayout) != VK_SUCCESS ||
			createSparseLayout(VK_NULL_HANDLE, psDsl, psStageLayout) != VK_SUCCESS ||
			createSparseLayout(vsDsl, psDsl, linkedLayout) != VK_SUCCESS)
		{
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create independent-set pipeline layouts");
		}

		// Descriptor pool & sets
		VkDescriptorPoolSize poolSizes[2]{};
		poolSizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		poolSizes[0].descriptorCount = 2u;
		poolSizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		poolSizes[1].descriptorCount = 1u;

		VkDescriptorPoolCreateInfo dpCi{};
		dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		dpCi.maxSets = 2u;
		dpCi.poolSizeCount = 2u;
		dpCi.pPoolSizes = poolSizes;
		if (vkCreateDescriptorPool(ctx.logicalDevice, &dpCi, nullptr, &res.descPool) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create descriptor pool");

		VkDescriptorSetLayout allocLayouts[2] = { vsDsl, psDsl };
		VkDescriptorSetAllocateInfo dsAi{};
		dsAi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		dsAi.descriptorPool = res.descPool;
		dsAi.descriptorSetCount = 2u;
		dsAi.pSetLayouts = allocLayouts;
		VkDescriptorSet descSets[2]{};
		if (vkAllocateDescriptorSets(ctx.logicalDevice, &dsAi, descSets) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to allocate descriptor sets");

		VkDescriptorBufferInfo vsBufInfo{ res.hostBuffer, actualVsUboOffset, sizeof(VsUboData) };
		VkDescriptorBufferInfo psBufInfo{ res.hostBuffer, psUboBaseOffset, sizeof(PsUboData) };
		VkDescriptorImageInfo texImgInfo{ res.sampler, texView, VK_IMAGE_LAYOUT_GENERAL };

		VkWriteDescriptorSet writes[3]{};
		writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[0].dstSet = descSets[0];
		writes[0].dstBinding = 0u;
		writes[0].descriptorCount = 1u;
		writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		writes[0].pBufferInfo = &vsBufInfo;

		writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[1].dstSet = descSets[1];
		writes[1].dstBinding = 0u;
		writes[1].descriptorCount = 1u;
		writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		writes[1].pBufferInfo = &psBufInfo;

		writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[2].dstSet = descSets[1];
		writes[2].dstBinding = 1u;
		writes[2].descriptorCount = 1u;
		writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		writes[2].pImageInfo = &texImgInfo;
		vkUpdateDescriptorSets(ctx.logicalDevice, 3u, writes, 0u, nullptr);

		// Build SPIR-V 1.3 modules via LatteSpirv::SpirvBuilder
		const std::vector<uint32_t> vsSpirv = BuildRung0VertexSpirv(ctx.hasShaderRoundingModeRte32);
		const std::vector<uint32_t> psSpirv = BuildRung0FragmentSpirv(ctx.hasShaderRoundingModeRte32);

		auto createShader = [&](const std::vector<uint32_t>& code, VkShaderModule& outMod) -> VkResult {
			VkShaderModuleCreateInfo smCi{};
			smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
			smCi.codeSize = code.size() * sizeof(uint32_t);
			smCi.pCode = code.data();
			VkResult r = vkCreateShaderModule(ctx.logicalDevice, &smCi, nullptr, &outMod);
			if (r == VK_SUCCESS)
				res.shaderModules.push_back(outMod);
			return r;
		};

		VkShaderModule vsMod = VK_NULL_HANDLE, psMod = VK_NULL_HANDLE;
		if (VkResult r = createShader(vsSpirv, vsMod); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::ShaderModuleCreateFailed, r == VK_ERROR_DEVICE_LOST, "VS module failed");
		if (VkResult r = createShader(psSpirv, psMod); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::ShaderModuleCreateFailed, r == VK_ERROR_DEVICE_LOST, "PS module failed");

		// 1. VI Library (R32G32B32A32_UINT @ Loc 0 + R16G16B16A16_UINT @ sparse Loc 2 + EDS1 topology/restart)
		VkPipeline viLib = VK_NULL_HANDLE;
		{
			VkVertexInputBindingDescription binding{ 0u, sizeof(Rung0Vertex), VK_VERTEX_INPUT_RATE_VERTEX };
			VkVertexInputAttributeDescription attribs[2]{
				{ 0u, 0u, VK_FORMAT_R32G32B32A32_UINT, offsetof(Rung0Vertex, posBe) },
				{ 2u, 0u, VK_FORMAT_R16G16B16A16_UINT, offsetof(Rung0Vertex, attr2Half) },
			};
			VkPipelineVertexInputStateCreateInfo viState{};
			viState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
			viState.vertexBindingDescriptionCount = 1u;
			viState.pVertexBindingDescriptions = &binding;
			viState.vertexAttributeDescriptionCount = 2u;
			viState.pVertexAttributeDescriptions = attribs;

			VkPipelineInputAssemblyStateCreateInfo iaState{};
			iaState.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
			iaState.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
			iaState.primitiveRestartEnable = VK_FALSE;

			const VkDynamicState viDyn[2] = {
				VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT,
				VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT,
			};
			VkPipelineDynamicStateCreateInfo dynState{};
			dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
			dynState.dynamicStateCount = 2u;
			dynState.pDynamicStates = viDyn;

			VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
			libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
			libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;

			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &libInfo;
			pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
			pipeInfo.pVertexInputState = &viState;
			pipeInfo.pInputAssemblyState = &iaState;
			pipeInfo.pDynamicState = &dynState;

			VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &viLib);
			if (r != VK_SUCCESS || viLib == VK_NULL_HANDLE)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "VI library failed");
			res.pipelines.push_back(viLib);
		}

		// 2. PreRast Library
		VkPipeline vsLib = VK_NULL_HANDLE;
		{
			VkPipelineShaderStageCreateInfo stage{};
			stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
			stage.module = vsMod;
			stage.pName = "main";

			VkPipelineViewportStateCreateInfo vpState{};
			vpState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
			vpState.viewportCount = 1u;
			vpState.scissorCount = 1u;

			VkPipelineRasterizationStateCreateInfo rsState{};
			rsState.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
			rsState.depthClampEnable = VK_FALSE;
			rsState.rasterizerDiscardEnable = VK_FALSE;
			rsState.polygonMode = VK_POLYGON_MODE_FILL;
			rsState.cullMode = VK_CULL_MODE_NONE;
			rsState.frontFace = VK_FRONT_FACE_CLOCKWISE;
			rsState.depthBiasEnable = VK_FALSE;
			rsState.lineWidth = 1.0f;

			const VkDynamicState preDyn[7] = {
				VK_DYNAMIC_STATE_VIEWPORT,
				VK_DYNAMIC_STATE_SCISSOR,
				VK_DYNAMIC_STATE_CULL_MODE_EXT,
				VK_DYNAMIC_STATE_FRONT_FACE_EXT,
				VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE_EXT,
				VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT,
				VK_DYNAMIC_STATE_DEPTH_BIAS,
			};
			VkPipelineDynamicStateCreateInfo dynState{};
			dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
			dynState.dynamicStateCount = 7u;
			dynState.pDynamicStates = preDyn;

			VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
			libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
			libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;

			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &libInfo;
			pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
			pipeInfo.stageCount = 1u;
			pipeInfo.pStages = &stage;
			pipeInfo.pViewportState = &vpState;
			pipeInfo.pRasterizationState = &rsState;
			pipeInfo.pDynamicState = &dynState;
			pipeInfo.layout = vsStageLayout;

			VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &vsLib);
			if (r != VK_SUCCESS || vsLib == VK_NULL_HANDLE)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "PreRast library failed");
			res.pipelines.push_back(vsLib);
		}

		// 3. FragShader Library
		VkPipeline psLib = VK_NULL_HANDLE;
		{
			VkPipelineShaderStageCreateInfo stage{};
			stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
			stage.module = psMod;
			stage.pName = "main";

			VkPipelineDepthStencilStateCreateInfo dsState{};
			dsState.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
			dsState.depthBoundsTestEnable = VK_FALSE;
			dsState.minDepthBounds = 0.0f;
			dsState.maxDepthBounds = 1.0f;

			VkPipelineMultisampleStateCreateInfo msState{};
			msState.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
			msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

			const VkDynamicState fragDyn[8] = {
				VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
				VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT,
				VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT,
				VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT,
				VK_DYNAMIC_STATE_STENCIL_OP_EXT,
				VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
				VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
				VK_DYNAMIC_STATE_STENCIL_REFERENCE,
			};
			VkPipelineDynamicStateCreateInfo dynState{};
			dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
			dynState.dynamicStateCount = 8u;
			dynState.pDynamicStates = fragDyn;

			VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
			libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
			libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;

			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &libInfo;
			pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
			pipeInfo.stageCount = 1u;
			pipeInfo.pStages = &stage;
			pipeInfo.pDepthStencilState = &dsState;
			pipeInfo.pMultisampleState = &msState;
			pipeInfo.pDynamicState = &dynState;
			pipeInfo.layout = psStageLayout;

			VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &psLib);
			if (r != VK_SUCCESS || psLib == VK_NULL_HANDLE)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "FragShader library failed");
			res.pipelines.push_back(psLib);
		}

		// 4. FO Libraries (opaque + constant-alpha blend) with VK_KHR_dynamic_rendering formats
		auto createFoLib = [&](bool blendEnable, VkPipeline& outPipe) -> VkResult {
			VkPipelineColorBlendAttachmentState att{};
			att.blendEnable = blendEnable ? VK_TRUE : VK_FALSE;
			att.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
			att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
			att.colorBlendOp = VK_BLEND_OP_ADD;
			att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
			att.alphaBlendOp = VK_BLEND_OP_ADD;
			att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

			VkPipelineColorBlendStateCreateInfo blendState{};
			blendState.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
			blendState.attachmentCount = 1u;
			blendState.pAttachments = &att;

			VkPipelineMultisampleStateCreateInfo msState{};
			msState.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
			msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

			const VkDynamicState foDyn[1] = { VK_DYNAMIC_STATE_BLEND_CONSTANTS };
			VkPipelineDynamicStateCreateInfo dynState{};
			dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
			dynState.dynamicStateCount = 1u;
			dynState.pDynamicStates = foDyn;

			const VkFormat colorFmt = VK_FORMAT_R8G8B8A8_UNORM;
			VkPipelineRenderingCreateInfoKHR rendInfo{};
			rendInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
			rendInfo.colorAttachmentCount = 1u;
			rendInfo.pColorAttachmentFormats = &colorFmt;
			rendInfo.depthAttachmentFormat = depthStencilFormat;
			rendInfo.stencilAttachmentFormat = depthStencilFormat;

			VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
			libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
			libInfo.pNext = &rendInfo;
			libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;

			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &libInfo;
			pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
			pipeInfo.pColorBlendState = &blendState;
			pipeInfo.pMultisampleState = &msState;
			pipeInfo.pDynamicState = &dynState;

			VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &outPipe);
			if (r == VK_SUCCESS && outPipe != VK_NULL_HANDLE)
				res.pipelines.push_back(outPipe);
			return r;
		};

		VkPipeline foLibOpaque = VK_NULL_HANDLE, foLibBlend = VK_NULL_HANDLE;
		if (VkResult r = createFoLib(false, foLibOpaque); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "FO opaque library failed");
		if (VkResult r = createFoLib(true, foLibBlend); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "FO blend library failed");

		// Link 4-part pipelines (!LTO, VK_NULL_HANDLE cache) and measure secondLinkUs.
		auto linkFourPart = [&](VkPipeline foLib, VkPipeline& outLinked, uint64_t& outLinkUs) -> VkResult {
			const auto t0 = std::chrono::steady_clock::now();
			VkPipeline libs[4] = { viLib, vsLib, psLib, foLib };
			VkPipelineLibraryCreateInfoKHR linkInfo{};
			linkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
			linkInfo.libraryCount = 4u;
			linkInfo.pLibraries = libs;

			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &linkInfo;
			pipeInfo.layout = linkedLayout;

			VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &outLinked);
			outLinkUs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - t0).count());
			if (r == VK_SUCCESS && outLinked != VK_NULL_HANDLE)
				res.pipelines.push_back(outLinked);
			return r;
		};

		VkPipeline linkedBlend = VK_NULL_HANDLE, linkedOpaque = VK_NULL_HANDLE;
		uint64_t firstLinkUs = 0u, secondLinkUs = 0u;
		if (VkResult r = linkFourPart(foLibBlend, linkedBlend, firstLinkUs); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLinkFailed, r == VK_ERROR_DEVICE_LOST, "4-part blend link failed");
		if (VkResult r = linkFourPart(foLibOpaque, linkedOpaque, secondLinkUs); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLinkFailed, r == VK_ERROR_DEVICE_LOST, "4-part opaque link failed");
		out.secondLinkUs = secondLinkUs;

		if (secondLinkUs > kMaxFastLinkUs)
		{
			char msg[96]{};
			std::snprintf(msg, sizeof(msg), "secondLinkUs=%llu > %llu",
				static_cast<unsigned long long>(secondLinkUs),
				static_cast<unsigned long long>(kMaxFastLinkUs));
			return finish(false, FallbackReason::SlowFastLink, false, msg);
		}

		// Command pool, command buffer, fence
		VkCommandPoolCreateInfo cpCi{};
		cpCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		cpCi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		cpCi.queueFamilyIndex = ctx.graphicsQueueFamilyIndex;
		if (vkCreateCommandPool(ctx.logicalDevice, &cpCi, nullptr, &res.cmdPool) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "command pool failed");

		VkCommandBufferAllocateInfo cbAi{};
		cbAi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		cbAi.commandPool = res.cmdPool;
		cbAi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbAi.commandBufferCount = 1u;
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(ctx.logicalDevice, &cbAi, &cmd) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "command buffer alloc failed");

		VkFenceCreateInfo fCi{};
		fCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		if (vkCreateFence(ctx.logicalDevice, &fCi, nullptr, &res.fence) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "fence create failed");

		VkCommandBufferBeginInfo beginInfo{};
		beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		if (vkBeginCommandBuffer(cmd, &beginInfo) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "vkBeginCommandBuffer failed");

		// Transition texture to TRANSFER_DST, copy 4x4 texels, then transition all 3 images to GENERAL.
		{
			VkImageMemoryBarrier toDst{};
			toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toDst.image = texImg;
			toDst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u };
			toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				0u, 0u, nullptr, 0u, nullptr, 1u, &toDst);

			VkBufferImageCopy copy{};
			copy.bufferOffset = texStagingOffset;
			copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u };
			copy.imageExtent = { 4u, 4u, 1u };
			vkCmdCopyBufferToImage(cmd, res.hostBuffer, texImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);

			VkImageMemoryBarrier toGeneral[3]{};
			toGeneral[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			toGeneral[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			toGeneral[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
			toGeneral[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toGeneral[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toGeneral[0].image = texImg;
			toGeneral[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u };
			toGeneral[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			toGeneral[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

			toGeneral[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			toGeneral[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			toGeneral[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
			toGeneral[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toGeneral[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toGeneral[1].image = colorImg;
			toGeneral[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u };
			toGeneral[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;

			toGeneral[2].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			toGeneral[2].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			toGeneral[2].newLayout = VK_IMAGE_LAYOUT_GENERAL;
			toGeneral[2].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toGeneral[2].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toGeneral[2].image = depthImg;
			toGeneral[2].subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0u, 1u, 0u, 1u };
			toGeneral[2].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;

			vkCmdPipelineBarrier(
				cmd,
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
					VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
				0u, 0u, nullptr, 0u, nullptr, 3u, toGeneral);
		}

		// Begin VK_KHR_dynamic_rendering with VK_IMAGE_LAYOUT_GENERAL attachments
		VkRenderingAttachmentInfoKHR colorAtt{};
		colorAtt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
		colorAtt.imageView = colorView;
		colorAtt.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
		colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		colorAtt.clearValue.color.float32[0] = kSentinelRgba[0] / 255.0f;
		colorAtt.clearValue.color.float32[1] = kSentinelRgba[1] / 255.0f;
		colorAtt.clearValue.color.float32[2] = kSentinelRgba[2] / 255.0f;
		colorAtt.clearValue.color.float32[3] = 1.0f;

		VkRenderingAttachmentInfoKHR dsAtt{};
		dsAtt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
		dsAtt.imageView = depthView;
		dsAtt.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
		dsAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		dsAtt.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		dsAtt.clearValue.depthStencil.depth = 1.0f;
		dsAtt.clearValue.depthStencil.stencil = 0u;

		VkRenderingInfoKHR rendInfo{};
		rendInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR;
		rendInfo.renderArea = { { 0, 0 }, { kProbeWidth, kProbeHeight } };
		rendInfo.layerCount = 1u;
		rendInfo.colorAttachmentCount = 1u;
		rendInfo.pColorAttachments = &colorAtt;
		rendInfo.pDepthAttachment = &dsAtt;
		rendInfo.pStencilAttachment = &dsAtt;

		vkCmdBeginRenderingKHR(cmd, &rendInfo);

		const VkViewport vp{ 0.0f, 0.0f, static_cast<float>(kProbeWidth), static_cast<float>(kProbeHeight), 0.0f, 1.0f };
		const VkRect2D scissor{ { 0, 0 }, { kProbeWidth, kProbeHeight } };
		vkCmdSetViewport(cmd, 0u, 1u, &vp);
		vkCmdSetScissor(cmd, 0u, 1u, &scissor);

		const VkDeviceSize vbOffset = vertexSliceOffset;
		vkCmdBindVertexBuffers(cmd, 0u, 1u, &res.hostBuffer, &vbOffset);

		const float initBlendConsts[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
		auto bindSets = [&](uint32_t psSlot) {
			const uint32_t dynOffsets[2] = {
				static_cast<uint32_t>(uboAlign),
				static_cast<uint32_t>(static_cast<VkDeviceSize>(psSlot) * uboAlign),
			};
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linkedLayout, 0u, 2u, descSets, 2u, dynOffsets);
		};

		// Bind opaque pipeline + baseline dynamic state for Q0..Q2
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linkedOpaque);
		vkCmdSetPrimitiveTopologyEXT(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
		vkCmdSetPrimitiveRestartEnableEXT(cmd, VK_FALSE);
		vkCmdSetRasterizerDiscardEnableEXT(cmd, VK_FALSE);
		vkCmdSetCullModeEXT(cmd, VK_CULL_MODE_NONE);
		vkCmdSetFrontFaceEXT(cmd, VK_FRONT_FACE_CLOCKWISE);
		vkCmdSetDepthBiasEnableEXT(cmd, VK_FALSE);
		vkCmdSetDepthBias(cmd, 0.0f, 0.0f, 0.0f);
		vkCmdSetDepthTestEnableEXT(cmd, VK_FALSE);
		vkCmdSetDepthWriteEnableEXT(cmd, VK_FALSE);
		vkCmdSetDepthCompareOpEXT(cmd, VK_COMPARE_OP_LESS);
		vkCmdSetStencilTestEnableEXT(cmd, VK_FALSE);
		vkCmdSetStencilOpEXT(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
		vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
		vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
		vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0u);
		vkCmdSetBlendConstants(cmd, initBlendConsts);

		// Q0: textured 4-quadrant with sparse smooth/NoPerspective/Flat varyings + UINT/half decode + dynamic UBO offsets
		bindSets(1u);
		vkCmdDraw(cmd, 6u, 1u, q0First, 0u);

		// Q1: depth test + back-face cull + front-face + rasterizerDiscardEnable
		vkCmdSetDepthTestEnableEXT(cmd, VK_TRUE);
		vkCmdSetDepthWriteEnableEXT(cmd, VK_TRUE);
		vkCmdSetDepthCompareOpEXT(cmd, VK_COMPARE_OP_LESS);
		vkCmdSetCullModeEXT(cmd, VK_CULL_MODE_BACK_BIT);
		vkCmdSetFrontFaceEXT(cmd, VK_FRONT_FACE_CLOCKWISE);
		bindSets(2u); // Green z=0.3 CW
		vkCmdDraw(cmd, 6u, 1u, q1GreenFirst, 0u);
		bindSets(3u); // Red z=0.7 CW -> depth rejected
		vkCmdDraw(cmd, 6u, 1u, q1DepthRejFirst, 0u);
		// Red z=0.1 CCW -> back-face culled
		vkCmdDraw(cmd, 6u, 1u, q1BackfaceFirst, 0u);
		// Red z=0.05 CW -> rasterizer discarded
		vkCmdSetRasterizerDiscardEnableEXT(cmd, VK_TRUE);
		vkCmdDraw(cmd, 6u, 1u, q1DiscardFirst, 0u);
		vkCmdSetRasterizerDiscardEnableEXT(cmd, VK_FALSE);

		// Q2: dynamic topology switch TRIANGLE_LIST -> TRIANGLE_STRIP + OpKill + stencil REPLACE/EQUAL 0x5A
		vkCmdSetPrimitiveTopologyEXT(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
		vkCmdSetCullModeEXT(cmd, VK_CULL_MODE_NONE);
		vkCmdSetDepthTestEnableEXT(cmd, VK_FALSE);
		vkCmdSetDepthWriteEnableEXT(cmd, VK_FALSE);
		vkCmdSetStencilTestEnableEXT(cmd, VK_TRUE);
		vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
		vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
		vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0x5Au);
		vkCmdSetStencilOpEXT(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
			VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
		bindSets(4u); // OpKill on u < 0.5, right half writes stencil 0x5A
		vkCmdDraw(cmd, 4u, 1u, q2StripFirst, 0u);

		vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0x00u);
		vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0x5Au);
		vkCmdSetStencilOpEXT(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
			VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_EQUAL);
		bindSets(5u); // Bright Cyan where stencil == 0x5A
		vkCmdDraw(cmd, 4u, 1u, q2StripFirst, 0u);

		// Q3: constant-alpha blend over sentinel using second FO library
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linkedBlend);
		vkCmdSetPrimitiveTopologyEXT(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
		vkCmdSetStencilTestEnableEXT(cmd, VK_FALSE);
		vkCmdSetDepthTestEnableEXT(cmd, VK_FALSE);
		vkCmdSetDepthWriteEnableEXT(cmd, VK_FALSE);
		vkCmdSetCullModeEXT(cmd, VK_CULL_MODE_NONE);
		vkCmdSetRasterizerDiscardEnableEXT(cmd, VK_FALSE);
		vkCmdSetBlendConstants(cmd, initBlendConsts);
		bindSets(6u);
		vkCmdDraw(cmd, 6u, 1u, q3BlendFirst, 0u);

		vkCmdEndRenderingKHR(cmd);

		// Readback color RT to host buffer
		{
			VkImageMemoryBarrier toSrc{};
			toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			toSrc.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
			toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toSrc.image = colorImg;
			toSrc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u };
			toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				0u, 0u, nullptr, 0u, nullptr, 1u, &toSrc);

			VkBufferImageCopy copy{};
			copy.bufferOffset = readbackOffset;
			copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u };
			copy.imageExtent = { kProbeWidth, kProbeHeight, 1u };
			vkCmdCopyImageToBuffer(cmd, colorImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, res.hostBuffer, 1u, &copy);

			VkBufferMemoryBarrier toHost{};
			toHost.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
			toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toHost.buffer = res.hostBuffer;
			toHost.offset = readbackOffset;
			toHost.size = readbackAlignedSize;
			toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
				0u, 0u, nullptr, 1u, &toHost, 0u, nullptr);
		}

		if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "vkEndCommandBuffer failed");

		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = 1u;
		submit.pCommandBuffers = &cmd;
		if (VkResult r = vkQueueSubmit(ctx.graphicsQueue, 1u, &submit, res.fence); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::QueueSubmitFailed, r == VK_ERROR_DEVICE_LOST, "vkQueueSubmit failed");

		const VkResult waitRes = vkWaitForFences(ctx.logicalDevice, 1u, &res.fence, VK_TRUE, kProbeFenceTimeoutNs);
		if (waitRes == VK_TIMEOUT)
			return finish(false, FallbackReason::FenceTimeout, true, "vkWaitForFences timed out after 2000ms");
		if (waitRes != VK_SUCCESS)
			return finish(false, waitRes == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::QueueSubmitFailed, waitRes == VK_ERROR_DEVICE_LOST, "vkWaitForFences failed");

		if (!hostCoherent)
		{
			VkMappedMemoryRange inv{};
			inv.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
			inv.memory = res.hostMemory;
			inv.offset = readbackOffset;
			inv.size = VK_WHOLE_SIZE;
			vkInvalidateMappedMemoryRanges(ctx.logicalDevice, 1u, &inv);
		}

		std::array<uint8_t, kProbeReadbackBytes> pixels{};
		std::memcpy(pixels.data(), hostPtr + readbackOffset, pixels.size());
		const PixelCheckResult check = VerifyRung0ProbePixels(pixels.data(), pixels.size());
		if (!check.ok)
			return finish(false, check.failureReason, false, FormatPixelMismatchDetail(check));

		char detailBuf[96]{};
		std::snprintf(detailBuf, sizeof(detailBuf), "ok secondLinkUs=%llu", static_cast<unsigned long long>(secondLinkUs));
		return finish(true, FallbackReason::None, false, detailBuf);
	}

	SingleRungOutcome RunRung1LegacyGplProbe(
		const ProbeDeviceContext& ctx,
		FallbackReason injectedFailure)
	{
		const auto tStart = std::chrono::steady_clock::now();
		SingleRungOutcome out{};
		auto finish = [&](bool passed, FallbackReason reason, bool recreate, std::string detail) -> SingleRungOutcome {
			out.passed = passed;
			out.failureReason = reason;
			out.needsDeviceRecreate = recreate || ReasonRequiresDeviceRecreate(reason);
			out.elapsedUs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - tStart).count());
			out.detail = std::move(detail);
			return out;
		};

		if (injectedFailure != FallbackReason::None)
		{
			return finish(
				false,
				injectedFailure,
				ReasonRequiresDeviceRecreate(injectedFailure),
				std::string("injected_fault:") + FallbackReasonToString(injectedFailure));
		}

		if (ctx.physicalDevice == VK_NULL_HANDLE || ctx.logicalDevice == VK_NULL_HANDLE || ctx.graphicsQueue == VK_NULL_HANDLE)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "null Vulkan handles");

		ScopedProbeResources res{};
		res.dev = ctx.logicalDevice;

		VkPhysicalDeviceMemoryProperties memProps{};
		vkGetPhysicalDeviceMemoryProperties(ctx.physicalDevice, &memProps);

		const VkDeviceSize uboAlign = AlignUp(
			std::max<VkDeviceSize>(256u, std::max(ctx.minUniformBufferOffsetAlignment, ctx.nonCoherentAtomSize)),
			256u);
		const VkDeviceSize vertexSliceOffset = 0u;
		const VkDeviceSize vsUboOffset = uboAlign;
		const VkDeviceSize psUboOffset = vsUboOffset + uboAlign * 2u;
		const VkDeviceSize texStagingOffset = psUboOffset + uboAlign * 2u;
		const VkDeviceSize readbackOffset = texStagingOffset + uboAlign;
		const VkDeviceSize readbackAlignedSize = AlignUp(kProbeReadbackBytes, uboAlign);
		const VkDeviceSize totalBufferSize = readbackOffset + readbackAlignedSize;

		bool hostCoherent = false;
		if (!CreateProbeHostBuffer(ctx, memProps, res, totalBufferSize, hostCoherent))
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create host buffer");

		std::vector<Rung1Vertex> verts;
		verts.reserve(12u);
		const uint32_t q0First = static_cast<uint32_t>(verts.size());
		AppendRung1QuadList(verts, -1.0f, -1.0f, 0.0f, 0.0f);
		const uint32_t q1First = static_cast<uint32_t>(verts.size());
		AppendRung1QuadList(verts, 0.0f, -1.0f, 1.0f, 0.0f);

		uint8_t* hostPtr = static_cast<uint8_t*>(res.hostMapped);
		std::memcpy(hostPtr + vertexSliceOffset, verts.data(), verts.size() * sizeof(Rung1Vertex));

		const float vsPoison[4] = { 0.0f, 0.0f, 99.0f, 99.0f };
		const float vsValid[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
		std::memcpy(hostPtr + vsUboOffset, vsPoison, sizeof(vsPoison));
		std::memcpy(hostPtr + vsUboOffset + uboAlign, vsValid, sizeof(vsValid));

		const float psPoison[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		const float psValid[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		std::memcpy(hostPtr + psUboOffset, psPoison, sizeof(psPoison));
		std::memcpy(hostPtr + psUboOffset + uboAlign, psValid, sizeof(psValid));

		const auto texData = BuildFourQuadrantTexture4x4();
		std::memcpy(hostPtr + texStagingOffset, texData.data(), texData.size());

		if (!hostCoherent)
		{
			VkMappedMemoryRange range{};
			range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
			range.memory = res.hostMemory;
			range.offset = 0u;
			range.size = VK_WHOLE_SIZE;
			vkFlushMappedMemoryRanges(ctx.logicalDevice, 1u, &range);
		}

		VkImage colorImg = VK_NULL_HANDLE, texImg = VK_NULL_HANDLE;
		VkImageView colorView = VK_NULL_HANDLE, texView = VK_NULL_HANDLE;
		if (!CreateProbeImage2D(ctx, memProps, res, kProbeWidth, kProbeHeight,
				VK_FORMAT_R8G8B8A8_UNORM,
				VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
				VK_IMAGE_ASPECT_COLOR_BIT, colorImg, colorView) ||
			!CreateProbeImage2D(ctx, memProps, res, 4u, 4u,
				VK_FORMAT_R8G8B8A8_UNORM,
				VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				VK_IMAGE_ASPECT_COLOR_BIT, texImg, texView))
		{
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "failed to create legacy probe images");
		}

		// Traditional VkRenderPass + VkFramebuffer
		{
			VkAttachmentDescription att{};
			att.format = VK_FORMAT_R8G8B8A8_UNORM;
			att.samples = VK_SAMPLE_COUNT_1_BIT;
			att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
			att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

			VkAttachmentReference colorRef{ 0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
			VkSubpassDescription subpass{};
			subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
			subpass.colorAttachmentCount = 1u;
			subpass.pColorAttachments = &colorRef;

			VkSubpassDependency dep{};
			dep.srcSubpass = 0u;
			dep.dstSubpass = VK_SUBPASS_EXTERNAL;
			dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
			dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

			VkRenderPassCreateInfo rpCi{};
			rpCi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
			rpCi.attachmentCount = 1u;
			rpCi.pAttachments = &att;
			rpCi.subpassCount = 1u;
			rpCi.pSubpasses = &subpass;
			rpCi.dependencyCount = 1u;
			rpCi.pDependencies = &dep;
			if (vkCreateRenderPass(ctx.logicalDevice, &rpCi, nullptr, &res.renderPass) != VK_SUCCESS)
				return finish(false, FallbackReason::VkResourceAllocFailed, false, "vkCreateRenderPass failed");

			VkFramebufferCreateInfo fbCi{};
			fbCi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
			fbCi.renderPass = res.renderPass;
			fbCi.attachmentCount = 1u;
			fbCi.pAttachments = &colorView;
			fbCi.width = kProbeWidth;
			fbCi.height = kProbeHeight;
			fbCi.layers = 1u;
			if (vkCreateFramebuffer(ctx.logicalDevice, &fbCi, nullptr, &res.framebuffer) != VK_SUCCESS)
				return finish(false, FallbackReason::VkResourceAllocFailed, false, "vkCreateFramebuffer failed");
		}

		VkSamplerCreateInfo sci{};
		sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		sci.magFilter = VK_FILTER_NEAREST;
		sci.minFilter = VK_FILTER_NEAREST;
		sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		if (vkCreateSampler(ctx.logicalDevice, &sci, nullptr, &res.sampler) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "sampler failed");

		VkDescriptorSetLayoutBinding vsBind{ 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1u, VK_SHADER_STAGE_VERTEX_BIT, nullptr };
		VkDescriptorSetLayoutCreateInfo vsDslCi{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0u, 1u, &vsBind };
		VkDescriptorSetLayout vsDsl = VK_NULL_HANDLE;
		if (vkCreateDescriptorSetLayout(ctx.logicalDevice, &vsDslCi, nullptr, &vsDsl) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "VS DSL failed");
		res.dsls.push_back(vsDsl);

		VkDescriptorSetLayoutBinding psBinds[2]{
			{ 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
			{ 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
		};
		VkDescriptorSetLayoutCreateInfo psDslCi{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0u, 2u, psBinds };
		VkDescriptorSetLayout psDsl = VK_NULL_HANDLE;
		if (vkCreateDescriptorSetLayout(ctx.logicalDevice, &psDslCi, nullptr, &psDsl) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "PS DSL failed");
		res.dsls.push_back(psDsl);

		auto createSparseLayout = [&](VkDescriptorSetLayout s0, VkDescriptorSetLayout s1, VkPipelineLayout& outLayout) -> VkResult {
			VkDescriptorSetLayout sets[2] = { s0, s1 };
			VkPipelineLayoutCreateInfo plCi{};
			plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
			plCi.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
			plCi.setLayoutCount = 2u;
			plCi.pSetLayouts = sets;
			VkResult r = vkCreatePipelineLayout(ctx.logicalDevice, &plCi, nullptr, &outLayout);
			if (r == VK_SUCCESS)
				res.pipelineLayouts.push_back(outLayout);
			return r;
		};

		VkPipelineLayout vsStageLayout = VK_NULL_HANDLE, psStageLayout = VK_NULL_HANDLE, linkedLayout = VK_NULL_HANDLE;
		if (createSparseLayout(vsDsl, VK_NULL_HANDLE, vsStageLayout) != VK_SUCCESS ||
			createSparseLayout(VK_NULL_HANDLE, psDsl, psStageLayout) != VK_SUCCESS ||
			createSparseLayout(vsDsl, psDsl, linkedLayout) != VK_SUCCESS)
		{
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "legacy independent-set layouts failed");
		}

		VkDescriptorPoolSize poolSizes[2]{
			{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2u },
			{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u },
		};
		VkDescriptorPoolCreateInfo dpCi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0u, 2u, 2u, poolSizes };
		if (vkCreateDescriptorPool(ctx.logicalDevice, &dpCi, nullptr, &res.descPool) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "desc pool failed");

		VkDescriptorSetLayout allocLayouts[2] = { vsDsl, psDsl };
		VkDescriptorSetAllocateInfo dsAi{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, res.descPool, 2u, allocLayouts };
		VkDescriptorSet descSets[2]{};
		if (vkAllocateDescriptorSets(ctx.logicalDevice, &dsAi, descSets) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "desc set alloc failed");

		VkDescriptorBufferInfo vsBufInfo{ res.hostBuffer, vsUboOffset, sizeof(vsValid) };
		VkDescriptorBufferInfo psBufInfo{ res.hostBuffer, psUboOffset, sizeof(psValid) };
		VkDescriptorImageInfo texImgInfo{ res.sampler, texView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		VkWriteDescriptorSet writes[3]{};
		writes[0] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets[0], 0u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &vsBufInfo, nullptr };
		writes[1] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets[1], 0u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &psBufInfo, nullptr };
		writes[2] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets[1], 1u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &texImgInfo, nullptr, nullptr };
		vkUpdateDescriptorSets(ctx.logicalDevice, 3u, writes, 0u, nullptr);

		// SPIR-V 1.0 shader modules
		const std::vector<uint32_t> vsSpirv = BuildRung1VertexSpirv10();
		const std::vector<uint32_t> psSpirv = BuildRung1FragmentSpirv10();
		VkShaderModule vsMod = VK_NULL_HANDLE, psMod = VK_NULL_HANDLE;
		{
			VkShaderModuleCreateInfo smCi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0u, vsSpirv.size() * sizeof(uint32_t), vsSpirv.data() };
			if (VkResult r = vkCreateShaderModule(ctx.logicalDevice, &smCi, nullptr, &vsMod); r != VK_SUCCESS)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::ShaderModuleCreateFailed, r == VK_ERROR_DEVICE_LOST, "legacy VS module failed");
			res.shaderModules.push_back(vsMod);

			smCi.codeSize = psSpirv.size() * sizeof(uint32_t);
			smCi.pCode = psSpirv.data();
			if (VkResult r = vkCreateShaderModule(ctx.logicalDevice, &smCi, nullptr, &psMod); r != VK_SUCCESS)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::ShaderModuleCreateFailed, r == VK_ERROR_DEVICE_LOST, "legacy PS module failed");
			res.shaderModules.push_back(psMod);
		}

		const VkPipelineCreateFlags libFlags =
			VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;

		// VI library (typed float)
		VkPipeline viLib = VK_NULL_HANDLE;
		{
			VkVertexInputBindingDescription binding{ 0u, sizeof(Rung1Vertex), VK_VERTEX_INPUT_RATE_VERTEX };
			VkVertexInputAttributeDescription attribs[2]{
				{ 0u, 0u, VK_FORMAT_R32G32_SFLOAT, offsetof(Rung1Vertex, x) },
				{ 1u, 0u, VK_FORMAT_R32G32_SFLOAT, offsetof(Rung1Vertex, u) },
			};
			VkPipelineVertexInputStateCreateInfo viState{};
			viState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
			viState.vertexBindingDescriptionCount = 1u;
			viState.pVertexBindingDescriptions = &binding;
			viState.vertexAttributeDescriptionCount = 2u;
			viState.pVertexAttributeDescriptions = attribs;

			VkPipelineInputAssemblyStateCreateInfo iaState{};
			iaState.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
			iaState.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

			VkGraphicsPipelineLibraryCreateInfoEXT libInfo{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, nullptr, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT };
			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &libInfo;
			pipeInfo.flags = libFlags;
			pipeInfo.pVertexInputState = &viState;
			pipeInfo.pInputAssemblyState = &iaState;
			if (VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &viLib); r != VK_SUCCESS || viLib == VK_NULL_HANDLE)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "legacy VI lib failed");
			res.pipelines.push_back(viLib);
		}

		// PreRast library
		VkPipeline vsLib = VK_NULL_HANDLE;
		{
			VkPipelineShaderStageCreateInfo stage{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0u, VK_SHADER_STAGE_VERTEX_BIT, vsMod, "main", nullptr };
			VkPipelineViewportStateCreateInfo vpState{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0u, 1u, nullptr, 1u, nullptr };
			VkPipelineRasterizationStateCreateInfo rsState{};
			rsState.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
			rsState.polygonMode = VK_POLYGON_MODE_FILL;
			rsState.cullMode = VK_CULL_MODE_NONE;
			rsState.frontFace = VK_FRONT_FACE_CLOCKWISE;
			rsState.lineWidth = 1.0f;

			const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
			VkPipelineDynamicStateCreateInfo dynState{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0u, 2u, dyn };
			VkGraphicsPipelineLibraryCreateInfoEXT libInfo{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, nullptr, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT };

			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &libInfo;
			pipeInfo.flags = libFlags;
			pipeInfo.stageCount = 1u;
			pipeInfo.pStages = &stage;
			pipeInfo.pViewportState = &vpState;
			pipeInfo.pRasterizationState = &rsState;
			pipeInfo.pDynamicState = &dynState;
			pipeInfo.layout = vsStageLayout;
			pipeInfo.renderPass = res.renderPass;
			if (VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &vsLib); r != VK_SUCCESS || vsLib == VK_NULL_HANDLE)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "legacy PreRast lib failed");
			res.pipelines.push_back(vsLib);
		}

		// FragShader library
		VkPipeline psLib = VK_NULL_HANDLE;
		{
			VkPipelineShaderStageCreateInfo stage{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0u, VK_SHADER_STAGE_FRAGMENT_BIT, psMod, "main", nullptr };
			VkPipelineDepthStencilStateCreateInfo dsState{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
			VkPipelineMultisampleStateCreateInfo msState{};
			msState.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
			msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
			VkGraphicsPipelineLibraryCreateInfoEXT libInfo{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, nullptr, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT };

			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &libInfo;
			pipeInfo.flags = libFlags;
			pipeInfo.stageCount = 1u;
			pipeInfo.pStages = &stage;
			pipeInfo.pDepthStencilState = &dsState;
			pipeInfo.pMultisampleState = &msState;
			pipeInfo.layout = psStageLayout;
			pipeInfo.renderPass = res.renderPass;
			if (VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &psLib); r != VK_SUCCESS || psLib == VK_NULL_HANDLE)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "legacy FragShader lib failed");
			res.pipelines.push_back(psLib);
		}

		// Two FO libraries so secondLinkUs measures a fresh fast-link against precompiled stages.
		auto createLegacyFo = [&](VkColorComponentFlags writeMask, VkPipeline& outPipe) -> VkResult {
			VkPipelineColorBlendAttachmentState att{};
			att.blendEnable = VK_FALSE;
			att.colorWriteMask = writeMask;
			VkPipelineColorBlendStateCreateInfo blendState{};
			blendState.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
			blendState.attachmentCount = 1u;
			blendState.pAttachments = &att;
			VkPipelineMultisampleStateCreateInfo msState{};
			msState.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
			msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
			VkGraphicsPipelineLibraryCreateInfoEXT libInfo{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, nullptr, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT };

			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &libInfo;
			pipeInfo.flags = libFlags;
			pipeInfo.pColorBlendState = &blendState;
			pipeInfo.pMultisampleState = &msState;
			pipeInfo.renderPass = res.renderPass;
			VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &outPipe);
			if (r == VK_SUCCESS && outPipe != VK_NULL_HANDLE)
				res.pipelines.push_back(outPipe);
			return r;
		};

		const VkColorComponentFlags rgbaMask =
			VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
		const VkColorComponentFlags rgbMask =
			VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
		VkPipeline foLib1 = VK_NULL_HANDLE, foLib2 = VK_NULL_HANDLE;
		if (VkResult r = createLegacyFo(rgbMask, foLib1); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "legacy FO1 lib failed");
		if (VkResult r = createLegacyFo(rgbaMask, foLib2); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLibCreateFailed, r == VK_ERROR_DEVICE_LOST, "legacy FO2 lib failed");

		auto linkLegacy = [&](VkPipeline foLib, bool lto, VkPipeline& outPipe, uint64_t& outUs) -> VkResult {
			const auto t0 = std::chrono::steady_clock::now();
			VkPipeline libs[4] = { viLib, vsLib, psLib, foLib };
			VkPipelineLibraryCreateInfoKHR linkInfo{ VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4u, libs };
			VkGraphicsPipelineCreateInfo pipeInfo{};
			pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeInfo.pNext = &linkInfo;
			pipeInfo.flags = lto ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0u;
			pipeInfo.layout = linkedLayout;
			pipeInfo.renderPass = res.renderPass;
			VkResult r = vkCreateGraphicsPipelines(ctx.logicalDevice, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &outPipe);
			outUs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - t0).count());
			if (r == VK_SUCCESS && outPipe != VK_NULL_HANDLE)
				res.pipelines.push_back(outPipe);
			return r;
		};

		VkPipeline fastWarm = VK_NULL_HANDLE, fastPipe = VK_NULL_HANDLE, ltoPipe = VK_NULL_HANDLE;
		uint64_t warmLinkUs = 0u, secondLinkUs = 0u, ltoLinkUs = 0u;
		if (VkResult r = linkLegacy(foLib1, false, fastWarm, warmLinkUs); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLinkFailed, r == VK_ERROR_DEVICE_LOST, "legacy fast-link 1 failed");
		if (VkResult r = linkLegacy(foLib2, false, fastPipe, secondLinkUs); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::PipelineLinkFailed, r == VK_ERROR_DEVICE_LOST, "legacy fast-link 2 failed");
		out.secondLinkUs = secondLinkUs;

		if (secondLinkUs > kMaxFastLinkUs)
		{
			char msg[96]{};
			std::snprintf(msg, sizeof(msg), "legacy secondLinkUs=%llu > %llu",
				static_cast<unsigned long long>(secondLinkUs),
				static_cast<unsigned long long>(kMaxFastLinkUs));
			return finish(false, FallbackReason::LegacySlowFastLink, false, msg);
		}

		if (ctx.legacyGplLtoEnabled)
		{
			if (VkResult r = linkLegacy(foLib2, true, ltoPipe, ltoLinkUs); r != VK_SUCCESS)
				return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::LegacyQ1LtoLink, r == VK_ERROR_DEVICE_LOST, "legacy LTO link failed");
		}

		// Record single command buffer
		VkCommandPoolCreateInfo cpCi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, ctx.graphicsQueueFamilyIndex };
		if (vkCreateCommandPool(ctx.logicalDevice, &cpCi, nullptr, &res.cmdPool) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "legacy cmd pool failed");

		VkCommandBufferAllocateInfo cbAi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, res.cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1u };
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(ctx.logicalDevice, &cbAi, &cmd) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "legacy cmd buf failed");

		VkFenceCreateInfo fCi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0u };
		if (vkCreateFence(ctx.logicalDevice, &fCi, nullptr, &res.fence) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "legacy fence failed");

		VkCommandBufferBeginInfo beginInfo{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
		if (vkBeginCommandBuffer(cmd, &beginInfo) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "legacy begin cmd failed");

		// Upload 4x4 texture -> SHADER_READ_ONLY_OPTIMAL
		{
			VkImageMemoryBarrier toDst{};
			toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toDst.image = texImg;
			toDst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u };
			toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &toDst);

			VkBufferImageCopy copy{};
			copy.bufferOffset = texStagingOffset;
			copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u };
			copy.imageExtent = { 4u, 4u, 1u };
			vkCmdCopyBufferToImage(cmd, res.hostBuffer, texImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);

			VkImageMemoryBarrier toRead{};
			toRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toRead.image = texImg;
			toRead.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u };
			toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &toRead);
		}

		VkClearValue clearVal{};
		clearVal.color.float32[0] = kSentinelRgba[0] / 255.0f;
		clearVal.color.float32[1] = kSentinelRgba[1] / 255.0f;
		clearVal.color.float32[2] = kSentinelRgba[2] / 255.0f;
		clearVal.color.float32[3] = 1.0f;

		VkRenderPassBeginInfo rpBi{};
		rpBi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		rpBi.renderPass = res.renderPass;
		rpBi.framebuffer = res.framebuffer;
		rpBi.renderArea = { { 0, 0 }, { kProbeWidth, kProbeHeight } };
		rpBi.clearValueCount = 1u;
		rpBi.pClearValues = &clearVal;
		vkCmdBeginRenderPass(cmd, &rpBi, VK_SUBPASS_CONTENTS_INLINE);

		const VkViewport vp{ 0.0f, 0.0f, static_cast<float>(kProbeWidth), static_cast<float>(kProbeHeight), 0.0f, 1.0f };
		const VkRect2D scissor{ { 0, 0 }, { kProbeWidth, kProbeHeight } };
		vkCmdSetViewport(cmd, 0u, 1u, &vp);
		vkCmdSetScissor(cmd, 0u, 1u, &scissor);

		const VkDeviceSize vbOffset = vertexSliceOffset;
		vkCmdBindVertexBuffers(cmd, 0u, 1u, &res.hostBuffer, &vbOffset);

		const uint32_t dynOffsets[2] = { static_cast<uint32_t>(uboAlign), static_cast<uint32_t>(uboAlign) };
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linkedLayout, 0u, 2u, descSets, 2u, dynOffsets);

		// Q0: fast-linked pipeline
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fastPipe);
		vkCmdDraw(cmd, 6u, 1u, q0First, 0u);

		// Q1: LTO-linked pipeline (when LTO is enabled)
		if (ctx.legacyGplLtoEnabled && ltoPipe != VK_NULL_HANDLE)
		{
			vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ltoPipe);
			vkCmdDraw(cmd, 6u, 1u, q1First, 0u);
		}

		vkCmdEndRenderPass(cmd);

		// Copy color RT (already TRANSFER_SRC_OPTIMAL from render pass finalLayout) to readback slice
		{
			VkBufferImageCopy copy{};
			copy.bufferOffset = readbackOffset;
			copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u };
			copy.imageExtent = { kProbeWidth, kProbeHeight, 1u };
			vkCmdCopyImageToBuffer(cmd, colorImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, res.hostBuffer, 1u, &copy);

			VkBufferMemoryBarrier toHost{};
			toHost.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
			toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			toHost.buffer = res.hostBuffer;
			toHost.offset = readbackOffset;
			toHost.size = readbackAlignedSize;
			toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
				0u, 0u, nullptr, 1u, &toHost, 0u, nullptr);
		}

		if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
			return finish(false, FallbackReason::VkResourceAllocFailed, false, "legacy end cmd failed");

		VkSubmitInfo submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0u, nullptr, nullptr, 1u, &cmd, 0u, nullptr };
		if (VkResult r = vkQueueSubmit(ctx.graphicsQueue, 1u, &submit, res.fence); r != VK_SUCCESS)
			return finish(false, r == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::QueueSubmitFailed, r == VK_ERROR_DEVICE_LOST, "legacy queue submit failed");

		const VkResult waitRes = vkWaitForFences(ctx.logicalDevice, 1u, &res.fence, VK_TRUE, kProbeFenceTimeoutNs);
		if (waitRes == VK_TIMEOUT)
			return finish(false, FallbackReason::FenceTimeout, true, "legacy fence timed out after 2000ms");
		if (waitRes != VK_SUCCESS)
			return finish(false, waitRes == VK_ERROR_DEVICE_LOST ? FallbackReason::DeviceLost : FallbackReason::QueueSubmitFailed, waitRes == VK_ERROR_DEVICE_LOST, "legacy fence wait failed");

		if (!hostCoherent)
		{
			VkMappedMemoryRange inv{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, res.hostMemory, readbackOffset, VK_WHOLE_SIZE };
			vkInvalidateMappedMemoryRanges(ctx.logicalDevice, 1u, &inv);
		}

		std::array<uint8_t, kProbeReadbackBytes> pixels{};
		std::memcpy(pixels.data(), hostPtr + readbackOffset, pixels.size());
		const PixelCheckResult check = VerifyRung1ProbePixels(pixels.data(), pixels.size(), ctx.legacyGplLtoEnabled);
		if (!check.ok)
			return finish(false, check.failureReason, false, FormatPixelMismatchDetail(check));

		char detailBuf[128]{};
		std::snprintf(detailBuf, sizeof(detailBuf), "ok secondLinkUs=%llu lto=%u",
			static_cast<unsigned long long>(secondLinkUs),
			ctx.legacyGplLtoEnabled ? 1u : 0u);
		return finish(true, FallbackReason::None, false, detailBuf);
	}

	PhaseBExecutionResult ExecutePhaseB(
		PhaseBExecutionInput& in,
		const DemoteAndRecreateDeviceFn& onDemote)
	{
		PhaseBExecutionResult res{};

		auto tierToActiveModeTelemetry = [&](ProbeTier tier) -> std::string {
			if (tier == ProbeTier::StatelessGplSpirv)
			{
				const auto mode = VulkanDeviceConfig::ClassifyShaderPipelineMode(
					true, in.directSpirvConfigEnabled, false);
				return VulkanDeviceConfig::ShaderPipelineModeTelemetryName(mode);
			}
			return std::string(ProbeTierToString(tier));
		};

		auto emitSidecar = [&](const PhaseBExecutionResult& r) {
			GpuShaderFallbackSidecar sc{};
			sc.schemaVersion = kSidecarSchemaVersion;
			sc.probeSchemaVersion = kShaderProbeSchemaVersion;
			sc.updatedAtEpochMs = CurrentEpochMs();
			sc.fallbackActive = r.fallbackActive;
			sc.userOverride = in.userOverride;
			sc.fingerprintKey = in.fingerprintKey;
			sc.gpuName = in.gpuName;
			sc.driverVersion = in.driverVersion;
			sc.requestedMode = in.requestedMode;
			sc.activeMode = r.activeModeTelemetry;
			sc.probeResult = r.probeResult;
			sc.fallbackReason = r.fallbackReason;
			sc.probeTimeUs = r.probeTimeUs;
			WriteGpuShaderFallbackSidecars(in.userDataSidecarPath, in.onlineDirSidecarPath, sc);
		};

		auto commitCacheComplete = [&](const PhaseBExecutionResult& r) {
			if (in.userOverride || in.cacheFilePath.empty())
				return;
			ProbeCacheEntry entry{};
			entry.fingerprintKey = in.fingerprintKey;
			entry.status = CacheStatus::Complete;
			entry.updatedAtEpochMs = CurrentEpochMs();
			entry.probingMode = r.finalTier;
			entry.activeMode = r.finalTier;
			entry.fallbackActive = r.fallbackActive;
			entry.probeResult = r.probeResult;
			entry.fallbackReason = r.fallbackReason;
			entry.probeTimeUs = r.probeTimeUs;
			UpsertCacheEntry(in.cache, std::move(entry));
			(void)WriteFileAtomicFlushed(in.cacheFilePath, SerializeProbeCacheJson(in.cache));
		};

		// Minimal safe-fallback VkDevice creation stripped all optional extensions.
		if (in.minimalDeviceFallback)
		{
			res.finalTier = ProbeTier::Monolithic;
			res.probeResult = ProbeResult::SkippedDeviceFallback;
			res.fallbackReason = FallbackReason::None;
			res.fallbackActive = !in.userOverride && (in.maxAllowedTier != ProbeTier::Monolithic);
			res.probeTimeUs = 0u;
			res.activeModeTelemetry = "monolithic";
			res.detail = "minimal_device_fallback";
			emitSidecar(res);
			return res;
		}

		// Phase A already resolved the verdict (warm cache hit, user override, broken RADV,
		// unsupported HW, or crash recovery directly into monolithic).
		if (!in.preDecision.runLiveProbe)
		{
			res.finalTier = in.preDecision.targetTier;
			res.probeResult = in.preDecision.finalResult;
			res.fallbackReason = in.preDecision.fallbackReason;
			res.fallbackActive = in.preDecision.fallbackActive;
			res.probeTimeUs = 0u;
			res.activeModeTelemetry = tierToActiveModeTelemetry(res.finalTier);
			res.detail = in.preDecision.priorCrashRecovered ? "phase_a_crash_recovery" : "phase_a_resolved";
			if (in.preDecision.commitCacheImmediately)
				commitCacheComplete(res);
			if (in.preDecision.writeSidecarImmediately)
				emitSidecar(res);
			return res;
		}

		// Live empirical probing loop (strictly monotonic DAG, max 2 iterations: Rung 0 -> Rung 1).
		ProbeTier currentTier = ClampTierToCeiling(in.preDecision.targetTier, in.maxAllowedTier);
		FallbackReason priorFailureReason = in.preDecision.priorCrashRecovered
			? FallbackReason::CrashedInProbe
			: FallbackReason::None;
		uint64_t totalProbeUs = 0u;
		std::string detailLog;

		for (int iter = 0; iter < 2; ++iter)
		{
			// Atomically flush in_progress breadcrumb BEFORE touching Vulkan ICD pipelines.
			if (!in.cacheFilePath.empty())
			{
				ProbeCacheEntry breadcrumb{};
				breadcrumb.fingerprintKey = in.fingerprintKey;
				breadcrumb.status = CacheStatus::InProgress;
				breadcrumb.updatedAtEpochMs = CurrentEpochMs();
				breadcrumb.probingMode = currentTier;
				breadcrumb.activeMode = ProbeTier::Monolithic;
				breadcrumb.fallbackActive = true;
				breadcrumb.probeResult = (currentTier == ProbeTier::StatelessGplSpirv)
					? ProbeResult::CrashedRecoveredLegacyGpl
					: ProbeResult::CrashedRecoveredMonolithic;
				breadcrumb.fallbackReason = FallbackReason::CrashedInProbe;
				breadcrumb.probeTimeUs = 0u;
				UpsertCacheEntry(in.cache, std::move(breadcrumb));
				(void)WriteFileAtomicFlushed(in.cacheFilePath, SerializeProbeCacheJson(in.cache));
			}

			SingleRungOutcome stepOut{};
			if (currentTier == ProbeTier::StatelessGplSpirv)
			{
				stepOut = RunRung0StatelessGplSpirvProbe(in.device, in.faultInjection.rung0Reason);
			}
			else if (currentTier == ProbeTier::LegacyGpl)
			{
				stepOut = RunRung1LegacyGplProbe(in.device, in.faultInjection.rung1Reason);
			}
			else
			{
				break;
			}

			totalProbeUs += stepOut.elapsedUs;
			if (!detailLog.empty())
				detailLog += "; ";
			detailLog += std::string(ProbeTierToString(currentTier)) + ":" +
				(stepOut.passed ? "pass" : FallbackReasonToString(stepOut.failureReason));
			if (!stepOut.detail.empty())
				detailLog += "(" + stepOut.detail + ")";

			PostProbeStepInput stepIn{};
			stepIn.probedTier = currentTier;
			stepIn.maxAllowedTier = in.maxAllowedTier;
			stepIn.passed = stepOut.passed;
			stepIn.stepFailureReason = stepOut.failureReason;
			stepIn.hwCanStatelessGpl = in.hwCanStatelessGpl;
			stepIn.hwCanLegacyGpl = in.hwCanLegacyGpl;
			stepIn.priorCrashRecovered = in.preDecision.priorCrashRecovered;
			stepIn.priorFailureReason = priorFailureReason;

			const PostProbeStepDecision stepDec = EvaluatePostProbeStep(stepIn);

			if (!stepOut.passed)
			{
				bool demoteOk = true;
				if (onDemote)
					demoteOk = onDemote(stepDec.nextTier, stepOut.needsDeviceRecreate, in.device);
				if (!demoteOk && stepDec.nextTier != ProbeTier::Monolithic)
				{
					// Recreating logical device for LegacyGpl failed -> drop directly to Monolithic.
					if (onDemote)
						(void)onDemote(ProbeTier::Monolithic, true, in.device);
					res.finalTier = ProbeTier::Monolithic;
					res.probeResult = ProbeResult::DemotedMonolithic;
					res.fallbackReason = stepOut.failureReason;
					res.fallbackActive = true;
					res.probeTimeUs = totalProbeUs;
					res.activeModeTelemetry = "monolithic";
					res.detail = detailLog + "; device_recreate_fallback_monolithic";
					commitCacheComplete(res);
					emitSidecar(res);
					return res;
				}
			}

			if (stepDec.finished)
			{
				res.finalTier = stepDec.nextTier;
				res.probeResult = stepDec.finalResult;
				res.fallbackReason = stepDec.finalFallbackReason;
				res.fallbackActive = stepDec.fallbackActive;
				res.probeTimeUs = totalProbeUs;
				res.activeModeTelemetry = tierToActiveModeTelemetry(res.finalTier);
				res.detail = detailLog;
				commitCacheComplete(res);
				emitSidecar(res);
				return res;
			}

			// Advance monotonically to the next rung (StatelessGplSpirv -> LegacyGpl).
			priorFailureReason = stepOut.failureReason;
			currentTier = stepDec.nextTier;
		}

		// Defensive fallback (unreachable for 2-rung DAG).
		res.finalTier = ProbeTier::Monolithic;
		res.probeResult = ProbeResult::DemotedMonolithic;
		res.fallbackReason = priorFailureReason;
		res.fallbackActive = true;
		res.probeTimeUs = totalProbeUs;
		res.activeModeTelemetry = "monolithic";
		res.detail = detailLog;
		commitCacheComplete(res);
		emitSidecar(res);
		return res;
	}

	RuntimeDeviceLostDemotionDecision PersistRuntimeDeviceLostDemotion(
		const RuntimeDeviceLostPersistInput& in)
	{
		RuntimeDeviceLostDemotionInput policyIn{};
		policyIn.userOverride = in.userOverride;
		policyIn.activeTier = in.activeTier;
		policyIn.hwCanLegacyGpl = in.hwCanLegacyGpl;
		policyIn.maxAllowedTier = in.maxAllowedTier;

		const RuntimeDeviceLostDemotionDecision dec = EvaluateRuntimeDeviceLostDemotion(policyIn);
		if (!dec.shouldDemote)
			return dec;

		const int64_t nowMs = CurrentEpochMs();
		if (!in.cacheFilePath.empty() && !in.fingerprintKey.empty())
		{
			ProbeCache cache = LoadProbeCacheFromDisk(in.cacheFilePath);
			UpsertCacheEntry(
				cache,
				BuildRuntimeDeviceLostCacheEntry(in.fingerprintKey, in.activeTier, dec, nowMs));
			(void)WriteFileAtomicFlushed(in.cacheFilePath, SerializeProbeCacheJson(cache));
		}

		const GpuShaderFallbackSidecar sc = BuildRuntimeDeviceLostSidecar(
			in.fingerprintKey,
			in.gpuName,
			in.driverVersion,
			in.requestedMode,
			dec,
			nowMs);
		WriteGpuShaderFallbackSidecars(in.userDataSidecarPath, in.onlineDirSidecarPath, sc);
		return dec;
	}
}
