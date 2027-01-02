#pragma once

#include <zarchive/zarchivereader.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace WuaCliConverterPolicy
{
	inline std::string ToLowerAscii(std::string_view input)
	{
		std::string out;
		out.reserve(input.size());
		for (unsigned char c : input)
		{
			if (c >= 'A' && c <= 'Z')
				out.push_back(static_cast<char>(c - 'A' + 'a'));
			else
				out.push_back(static_cast<char>(c));
		}
		return out;
	}

	inline std::string NormalizePathStringForCompare(const std::filesystem::path& rawPath)
	{
		std::error_code ec;
		std::filesystem::path p = std::filesystem::weakly_canonical(rawPath, ec);
		if (ec || p.empty())
		{
			ec.clear();
			p = std::filesystem::absolute(rawPath, ec);
			if (ec || p.empty())
				p = rawPath;
			p = p.lexically_normal();
		}
		else
		{
			p = p.lexically_normal();
		}

		std::string normalized = p.generic_string();
		while (normalized.size() > 1 && normalized.back() == '/')
		{
#if defined(_WIN32)
			if (normalized.size() == 3 && normalized[1] == ':' && normalized[2] == '/')
				break;
#endif
			normalized.pop_back();
		}
#if defined(_WIN32)
		normalized = ToLowerAscii(normalized);
#endif
		return normalized;
	}

	inline std::filesystem::path ResolveInputProtectionRoot(const std::filesystem::path& rawInput)
	{
		const std::string fileNameLower = ToLowerAscii(rawInput.filename().generic_string());
		if (fileNameLower == "title.tmd" && rawInput.has_parent_path())
			return rawInput.parent_path();

		if (fileNameLower.size() > 4 && fileNameLower.substr(fileNameLower.size() - 4) == ".rpx" &&
			rawInput.has_parent_path())
		{
			const std::filesystem::path parent = rawInput.parent_path();
			if (ToLowerAscii(parent.filename().generic_string()) == "code" && parent.has_parent_path())
				return parent.parent_path();
		}
		return rawInput;
	}

	inline bool IsPathSameOrInside(const std::filesystem::path& candidate, const std::filesystem::path& root)
	{
		const std::string normCandidate = NormalizePathStringForCompare(candidate);
		const std::string normRoot = NormalizePathStringForCompare(root);
		if (normCandidate.empty() || normRoot.empty())
			return false;
		if (normCandidate == normRoot)
			return true;
		if (normCandidate.size() <= normRoot.size())
			return false;
		if (normCandidate.compare(0, normRoot.size(), normRoot) != 0)
			return false;
		if (normRoot.back() == '/')
			return true;
		return normCandidate[normRoot.size()] == '/';
	}

	inline bool IsOutputPathInsideAnyInput(
		const std::filesystem::path& outputPath,
		const std::vector<std::filesystem::path>& inputPaths)
	{
		for (const auto& rawInput : inputPaths)
		{
			const std::filesystem::path protectedRoot = ResolveInputProtectionRoot(rawInput);
			if (IsPathSameOrInside(outputPath, protectedRoot))
				return true;
		}
		return false;
	}

	inline uint32_t ComputeWuaCopyPercent(uint64_t copiedBytes, uint64_t totalBytes) noexcept
	{
		if (totalBytes == 0)
			return 0u;
		if (copiedBytes >= totalBytes)
			return 99u;
		const uint64_t scaled = (copiedBytes <= (UINT64_MAX / 99ull))
			? (copiedBytes * 99ull) / totalBytes
			: static_cast<uint64_t>((static_cast<double>(copiedBytes) / static_cast<double>(totalBytes)) * 99.0);
		return static_cast<uint32_t>(std::min<uint64_t>(99ull, scaled));
	}

	inline bool ValidateWuaArchiveTitleRoots(
		ZArchiveReader& reader,
		const std::vector<std::string>& expectedRootDirs,
		std::string& missingRootOut)
	{
		missingRootOut.clear();
		for (const auto& rawRoot : expectedRootDirs)
		{
			std::string trimmed = rawRoot;
			while (!trimmed.empty() && trimmed.back() == '/')
				trimmed.pop_back();
			if (trimmed.empty())
				continue;
			const ZArchiveNodeHandle node = reader.LookUp(trimmed, false, true);
			if (node == ZARCHIVE_INVALID_NODE)
			{
				missingRootOut = trimmed;
				return false;
			}
		}
		return true;
	}
} // namespace WuaCliConverterPolicy
