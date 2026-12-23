#pragma once

// Runtime safeguard for custom Smash 4 NUD models (e.g. 4xM Melee Falco/Fox/Mewtwo/Charizard/
// Toon Link/Luigi/Lucas/Duck Hunt/Purin c08+ with vT=0x46/0x16/0x26/0x06) that pair a
// normal-mapped material shader (0x9A011063 / 0x9601106B) with a vertex buffer lacking
// a_Binormal (semantic 6) and/or a_Tangent (semantic 7).
//
// In Smash 4's fixed NUD attribute table (cross_f.rpx 0x1020A648):
//   semantic 0 = a_Position
//   semantic 1 = a_Normal
//   semantic 6 = a_Binormal
//   semantic 7 = a_Tangent
//
// When a custom NUD omits semantic 6/7 from its GX2FetchShader while the vertex shader reads
// them, LatteDecompiler leaves those input GPRs at vec4(0.0), causing zero-length TBN vectors
// (and normalize(0) -> NaN) that collapse diffuse/specular lighting to pitch black.
//
// Strictly gated to Smash 4 title IDs AND strictly inactive when the fetch shader already
// provides semantic 6/7 (0 bytes changed on Vanilla Smash 4 and all compliant meshes, zero
// mod-file mutations, zero guest RAM / determinism impact).

#include <cstdint>
#include <cstdio>
#include <string>

namespace LatteSmash4TangentFallback
{
	inline constexpr uint64_t kSmash4UsaTitleId = 0x0005000010144F00ull;
	inline constexpr uint64_t kSmash4EurTitleId = 0x0005000010145000ull;
	inline constexpr uint64_t kSmash4JpnTitleId = 0x0005000010110E00ull;

	inline constexpr uint32_t kNudSemanticNormal = 1u;
	inline constexpr uint32_t kNudSemanticBinormal = 6u;
	inline constexpr uint32_t kNudSemanticTangent = 7u;

	inline constexpr bool IsSmash4TitleId(uint64_t titleId) noexcept
	{
		return titleId == kSmash4UsaTitleId ||
			titleId == kSmash4EurTitleId ||
			titleId == kSmash4JpnTitleId;
	}

	struct MissingTangentPlan
	{
		uint32_t normalReg = 0u;   // 1..32 (0 = not available)
		uint32_t binormalReg = 0u; // 1..32 (0 = not missing / not needed)
		uint32_t tangentReg = 0u;  // 1..32 (0 = not missing / not needed)

		bool Active() const noexcept
		{
			return normalReg != 0u && (binormalReg != 0u || tangentReg != 0u);
		}
	};

	inline bool IsGprUsed(const uint8_t* gprUseMask, bool usesRelativeGPRRead, uint32_t regIdx) noexcept
	{
		if (regIdx == 0u || regIdx >= 128u)
			return false;
		if (usesRelativeGPRRead)
			return true;
		if (!gprUseMask)
			return false;
		return (gprUseMask[regIdx / 8u] & static_cast<uint8_t>(1u << (regIdx % 8u))) != 0u;
	}

	inline MissingTangentPlan AnalyzeMissingTangentSemantics(uint64_t titleId,
	                                                         uint32_t validFetchedSemanticMask,
	                                                         const uint32_t* vtxSemanticRegs32,
	                                                         const uint8_t* gprUseMask,
	                                                         bool usesRelativeGPRRead) noexcept
	{
		MissingTangentPlan plan{};
		if (!IsSmash4TitleId(titleId) || !vtxSemanticRegs32)
			return plan;
		if ((validFetchedSemanticMask & (1u << kNudSemanticNormal)) == 0u)
			return plan;

		for (uint32_t f = 0u; f < 32u; ++f)
		{
			const uint32_t sem = vtxSemanticRegs32[f];
			const uint32_t regIdx = f + 1u; // R0 is vertex/instance ID; VS attributes start at R1
			if (sem == kNudSemanticNormal)
			{
				if (plan.normalReg == 0u && IsGprUsed(gprUseMask, usesRelativeGPRRead, regIdx))
					plan.normalReg = regIdx;
			}
			else if (sem == kNudSemanticBinormal)
			{
				if (plan.binormalReg == 0u &&
				    (validFetchedSemanticMask & (1u << kNudSemanticBinormal)) == 0u &&
				    IsGprUsed(gprUseMask, usesRelativeGPRRead, regIdx))
				{
					plan.binormalReg = regIdx;
				}
			}
			else if (sem == kNudSemanticTangent)
			{
				if (plan.tangentReg == 0u &&
				    (validFetchedSemanticMask & (1u << kNudSemanticTangent)) == 0u &&
				    IsGprUsed(gprUseMask, usesRelativeGPRRead, regIdx))
				{
					plan.tangentReg = regIdx;
				}
			}
		}
		return plan;
	}

	inline std::string FormatGprName(uint32_t regIdx, bool isSignedIntDefault, bool useArrayGPRs)
	{
		char buf[32]{};
		if (useArrayGPRs)
			std::snprintf(buf, sizeof(buf), isSignedIntDefault ? "Ri[%u]" : "Rf[%u]", regIdx);
		else
			std::snprintf(buf, sizeof(buf), isSignedIntDefault ? "R%ui" : "R%uf", regIdx);
		return std::string(buf);
	}

	// Emits GLSL computing an exact unit-length right-handed orthonormal (T, B) pair from a_Normal
	// for any omitted semantic 6 (a_Binormal) and/or semantic 7 (a_Tangent). Never divides by zero
	// or produces NaN even for zero or polar normals (0, +/-1, 0).
	inline std::string BuildFallbackGlslSnippet(const MissingTangentPlan& plan,
	                                            bool isSignedIntDefault,
	                                            bool useArrayGPRs)
	{
		if (!plan.Active())
			return {};

		const std::string nVar = FormatGprName(plan.normalReg, isSignedIntDefault, useArrayGPRs);
		std::string out;
		out.reserve(512u);
		out += "// Smash 4 missing NUD tangent/binormal safeguard\r\n";
		out += "{\r\n";
		if (isSignedIntDefault)
			out += "vec3 _fgN = intBitsToFloat(" + nVar + ".xyz);\r\n";
		else
			out += "vec3 _fgN = " + nVar + ".xyz;\r\n";
		out += "float _fgLenSq = dot(_fgN, _fgN);\r\n";
		out += "_fgN = (_fgLenSq > 1e-8) ? (_fgN * inversesqrt(_fgLenSq)) : vec3(0.0, 0.0, 1.0);\r\n";
		out += "vec3 _fgUp = (abs(_fgN.y) < 0.99) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);\r\n";
		out += "vec3 _fgT = normalize(cross(_fgUp, _fgN));\r\n";
		out += "vec3 _fgB = cross(_fgN, _fgT);\r\n";
		if (plan.tangentReg != 0u)
		{
			const std::string tVar = FormatGprName(plan.tangentReg, isSignedIntDefault, useArrayGPRs);
			if (isSignedIntDefault)
				out += tVar + " = floatBitsToInt(vec4(_fgT, 1.0));\r\n";
			else
				out += tVar + " = vec4(_fgT, 1.0);\r\n";
		}
		if (plan.binormalReg != 0u)
		{
			const std::string bVar = FormatGprName(plan.binormalReg, isSignedIntDefault, useArrayGPRs);
			if (isSignedIntDefault)
				out += bVar + " = floatBitsToInt(vec4(_fgB, 1.0));\r\n";
			else
				out += bVar + " = vec4(_fgB, 1.0);\r\n";
		}
		out += "}\r\n";
		return out;
	}
} // namespace LatteSmash4TangentFallback
