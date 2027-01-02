#pragma once

// Pure C++20 VK_EXT_device_fault policy, PII-scrubbing sanitizer, address-range
// helper, and log report formatter.
//
// Intentionally free of Cemu runtime dependencies so standalone unit tests can
// verify address alignment, overflow safety, path/username redaction, and
// bounded output without requiring a live GPU or VK_ERROR_DEVICE_LOST event.

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace VulkanDeviceFault
{
	inline constexpr uint32_t kMaxAddressInfos = 32u;
	inline constexpr uint32_t kMaxVendorInfos = 32u;

	inline std::string_view TrimAscii(std::string_view sv) noexcept
	{
		while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0)
			sv.remove_prefix(1);
		while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0)
			sv.remove_suffix(1);
		return sv;
	}

	// Returns true ONLY when CEMU_VK_DEVICE_FAULT explicitly opts in to VK_EXT_device_fault
	// ("1", "true", "on", "yes", case-insensitive). Default is strictly OFF across all
	// drivers: VK_EXT_device_fault is a post-mortem diagnostic extension that can enable
	// driver/KMD GPUVM page-fault trapping or crash-analysis instrumentation at
	// vkCreateDevice time (observed causing deterministic VK_ERROR_DEVICE_LOST on boot
	// on AMD Windows amdvlk64.dll across RDNA 1-4 and iGPUs even in monolithic mode).
	inline bool IsDeviceFaultEnvEnabled(const char* envValue) noexcept
	{
		if (envValue == nullptr)
			return false;
		const std::string_view trimmed = TrimAscii(std::string_view(envValue));
		if (trimmed.empty())
			return false;
		auto eqIgnoreCase = [](std::string_view a, std::string_view b) noexcept {
			if (a.size() != b.size())
				return false;
			for (size_t i = 0; i < a.size(); ++i)
			{
				if (std::tolower(static_cast<unsigned char>(a[i])) !=
					std::tolower(static_cast<unsigned char>(b[i])))
					return false;
			}
			return true;
		};
		return eqIgnoreCase(trimmed, "1") ||
			eqIgnoreCase(trimmed, "true") ||
			eqIgnoreCase(trimmed, "on") ||
			eqIgnoreCase(trimmed, "yes");
	}

	inline constexpr const char* AddressTypeName(VkDeviceFaultAddressTypeEXT type) noexcept
	{
		switch (type)
		{
		case VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT:
			return "none";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT:
			return "invalid_read";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT:
			return "invalid_write";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT:
			return "invalid_execute";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT:
			return "instruction_pointer_unknown";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT:
			return "instruction_pointer_invalid";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT:
			return "instruction_pointer_fault";
		default:
			return "unknown";
		}
	}

	// Computes the inclusive [lo, hi] GPU virtual address block described by
	// VkDeviceFaultAddressInfoEXT (reportedAddress + power-of-two addressPrecision).
	// Overflow-safe for all uint64_t values including precision == 0 or non-power-of-two.
	inline constexpr std::pair<uint64_t, uint64_t> ComputeFaultAddressRange(
		uint64_t reportedAddress,
		uint64_t addressPrecision) noexcept
	{
		if (addressPrecision <= 1u)
			return { reportedAddress, reportedAddress };
		const bool isPowerOfTwo = (addressPrecision & (addressPrecision - 1u)) == 0u;
		if (isPowerOfTwo)
		{
			const uint64_t mask = addressPrecision - 1u;
			const uint64_t lo = reportedAddress & ~mask;
			const uint64_t hi = lo | mask;
			return { lo, hi };
		}
		// Defensive fallback if a buggy driver reports a non-power-of-two precision.
		const uint64_t delta = addressPrecision - 1u;
		const uint64_t hi = (UINT64_MAX - reportedAddress < delta)
			? UINT64_MAX
			: (reportedAddress + delta);
		return { reportedAddress, hi };
	}

	inline bool ContainsAsciiIgnoreCase(std::string_view haystack, std::string_view needle) noexcept
	{
		if (needle.empty() || needle.size() > haystack.size())
			return false;
		for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
		{
			bool match = true;
			for (size_t j = 0; j < needle.size(); ++j)
			{
				if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
					std::tolower(static_cast<unsigned char>(needle[j])))
				{
					match = false;
					break;
				}
			}
			if (match)
				return true;
		}
		return false;
	}

	// Sanitizes driver-provided fault description strings for crash-log safety:
	// - Clamps to VK_MAX_DESCRIPTION_SIZE and replaces non-printable / non-ASCII bytes with '?'.
	// - Redacts strings containing Windows/POSIX filesystem paths or local user/host identifiers.
	inline std::string SanitizeFaultText(
		std::string_view raw,
		std::span<const std::string_view> sensitiveTokens = {})
	{
		const size_t maxLen = std::min<size_t>(raw.size(), static_cast<size_t>(VK_MAX_DESCRIPTION_SIZE));
		std::string out;
		out.reserve(maxLen);
		for (size_t i = 0; i < maxLen; ++i)
		{
			const unsigned char c = static_cast<unsigned char>(raw[i]);
			if (c == '\0')
				break;
			out.push_back((c >= 0x20u && c < 0x7Fu) ? static_cast<char>(c) : '?');
		}
		while (!out.empty() && out.back() == ' ')
			out.pop_back();

		if (out.empty())
			return "(empty)";

		// Redact filesystem paths so local usernames or install paths never leak into auto crash logs.
		if (out.find('\\') != std::string::npos ||
			out.find(":/") != std::string::npos ||
			out.front() == '/' ||
			ContainsAsciiIgnoreCase(out, "/home/") ||
			ContainsAsciiIgnoreCase(out, "/users/") ||
			ContainsAsciiIgnoreCase(out, "/mnt/") ||
			ContainsAsciiIgnoreCase(out, "/var/") ||
			ContainsAsciiIgnoreCase(out, "/tmp/"))
		{
			return "(redacted: path)";
		}

		for (const std::string_view token : sensitiveTokens)
		{
			const std::string_view trimmed = TrimAscii(token);
			if (trimmed.size() >= 2u && ContainsAsciiIgnoreCase(out, trimmed))
				return "(redacted: host/user)";
		}

		return out;
	}

	// Formats a bounded, plain-ASCII, PII-scrubbed VK_EXT_device_fault summary for cemuLog_log.
	inline std::vector<std::string> FormatDeviceFaultSummary(
		const char* context,
		std::string_view driverDescription,
		uint32_t totalAddressInfos,
		std::span<const VkDeviceFaultAddressInfoEXT> addressInfos,
		uint32_t totalVendorInfos,
		std::span<const VkDeviceFaultVendorInfoEXT> vendorInfos,
		uint64_t vendorBinaryBytes,
		std::span<const std::string_view> sensitiveTokens = {})
	{
		std::vector<std::string> lines;
		const char* ctx = (context && context[0] != '\0') ? context : "unknown";
		const std::string cleanDesc = SanitizeFaultText(driverDescription, sensitiveTokens);

		char buf[512]{};
		std::snprintf(
			buf, sizeof(buf),
			"[Vulkan] Device fault (%s): \"%s\" (addresses=%u, vendorInfos=%u, vendorBinaryBytes=%llu)",
			ctx,
			cleanDesc.c_str(),
			totalAddressInfos,
			totalVendorInfos,
			static_cast<unsigned long long>(vendorBinaryBytes));
		lines.emplace_back(buf);

		const size_t addrCount = std::min<size_t>(addressInfos.size(), kMaxAddressInfos);
		for (size_t i = 0; i < addrCount; ++i)
		{
			const auto& a = addressInfos[i];
			const auto [lo, hi] = ComputeFaultAddressRange(a.reportedAddress, a.addressPrecision);
			std::snprintf(
				buf, sizeof(buf),
				"[Vulkan]   faultAddress[%zu]: %s 0x%016llx..0x%016llx (precision=0x%llx)",
				i,
				AddressTypeName(a.addressType),
				static_cast<unsigned long long>(lo),
				static_cast<unsigned long long>(hi),
				static_cast<unsigned long long>(a.addressPrecision));
			lines.emplace_back(buf);
		}
		if (totalAddressInfos > addrCount)
		{
			std::snprintf(
				buf, sizeof(buf),
				"[Vulkan]   ... %u additional fault address entries omitted",
				static_cast<unsigned>(totalAddressInfos - addrCount));
			lines.emplace_back(buf);
		}

		const size_t vendCount = std::min<size_t>(vendorInfos.size(), kMaxVendorInfos);
		for (size_t i = 0; i < vendCount; ++i)
		{
			const auto& v = vendorInfos[i];
			const size_t vLen = strnlen(v.description, VK_MAX_DESCRIPTION_SIZE);
			const std::string cleanVend = SanitizeFaultText(std::string_view(v.description, vLen), sensitiveTokens);
			std::snprintf(
				buf, sizeof(buf),
				"[Vulkan]   vendorFault[%zu]: \"%s\" (code=0x%llx, data=0x%llx)",
				i,
				cleanVend.c_str(),
				static_cast<unsigned long long>(v.vendorFaultCode),
				static_cast<unsigned long long>(v.vendorFaultData));
			lines.emplace_back(buf);
		}
		if (totalVendorInfos > vendCount)
		{
			std::snprintf(
				buf, sizeof(buf),
				"[Vulkan]   ... %u additional vendor fault entries omitted",
				static_cast<unsigned>(totalVendorInfos - vendCount));
			lines.emplace_back(buf);
		}

		return lines;
	}
}
