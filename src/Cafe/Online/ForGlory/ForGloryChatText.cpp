// SPDX-License-Identifier: GPL-2.0-or-later
#include "Cafe/Online/ForGlory/ForGloryChatText.h"

#include <algorithm>
#include <span>

namespace ForGloryOnline::ChatText
{
	namespace
	{
		struct Range
		{
			char32_t first;
			char32_t last;
		};

		constexpr Range kRemoved[] = {
			{ 0x00AD, 0x00AD },
			{ 0x034F, 0x034F },
			{ 0x061C, 0x061C },
			{ 0x115F, 0x1160 },
			{ 0x17B4, 0x17B5 },
			{ 0x180B, 0x180F },
			{ 0x200B, 0x200F },
			{ 0x2028, 0x202E },
			{ 0x2060, 0x206F },
			{ 0x3164, 0x3164 },
			{ 0xFE00, 0xFE0F },
			{ 0xFEFF, 0xFEFF },
			{ 0xFFA0, 0xFFA0 },
			{ 0xFFF0, 0xFFFB },
			{ 0xE000, 0xF8FF },
			{ 0xFDD0, 0xFDEF },
			{ 0x1D173, 0x1D17A },
			{ 0xE0000, 0xE0FFF },
			{ 0xF0000, 0x10FFFF },
		};

		constexpr Range kWhitespace[] = {
			{ 0x0020, 0x0020 },
			{ 0x00A0, 0x00A0 },
			{ 0x1680, 0x1680 },
			{ 0x2000, 0x200A },
			{ 0x202F, 0x202F },
			{ 0x205F, 0x205F },
			{ 0x3000, 0x3000 },
		};

		constexpr Range kCombining[] = {
			{ 0x0300, 0x036F },
			{ 0x0483, 0x0489 },
			{ 0x0591, 0x05BD },
			{ 0x0610, 0x061A },
			{ 0x064B, 0x065F },
			{ 0x0E31, 0x0E3A },
			{ 0x0E47, 0x0E4E },
			{ 0x1AB0, 0x1AFF },
			{ 0x1DC0, 0x1DFF },
			{ 0x20D0, 0x20FF },
			{ 0x302A, 0x302F },
			{ 0x3099, 0x309A },
			{ 0xFE20, 0xFE2F },
		};

		bool InRanges(std::span<const Range> ranges, char32_t cp) noexcept
		{
			return std::any_of(ranges.begin(), ranges.end(),
				[cp](const Range& r) { return cp >= r.first && cp <= r.last; });
		}

		bool IsRemoved(char32_t cp) noexcept
		{
			if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F))
				return true;
			if ((cp & 0xFFFEu) == 0xFFFEu)
				return true;
			return InRanges(kRemoved, cp);
		}

		void AppendUtf8(std::string* out, char32_t cp)
		{
			if (cp < 0x80)
			{
				out->push_back(static_cast<char>(cp));
			}
			else if (cp < 0x800)
			{
				out->push_back(static_cast<char>(0xC0u | (cp >> 6)));
				out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
			}
			else if (cp < 0x10000)
			{
				out->push_back(static_cast<char>(0xE0u | (cp >> 12)));
				out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
				out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
			}
			else
			{
				out->push_back(static_cast<char>(0xF0u | (cp >> 18)));
				out->push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
				out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
				out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
			}
		}

		size_t Utf8Length(char32_t cp) noexcept
		{
			return cp < 0x80 ? 1u : (cp < 0x800 ? 2u : (cp < 0x10000 ? 3u : 4u));
		}
	} // namespace

	std::optional<char32_t> DecodeUtf8(std::string_view text, size_t* pos)
	{
		const size_t i = *pos;
		if (i >= text.size())
			return std::nullopt;
		const auto byte = [&](size_t k) { return static_cast<unsigned char>(text[k]); };
		const unsigned char b0 = byte(i);
		if (b0 < 0x80)
		{
			*pos = i + 1;
			return b0;
		}
		size_t len = 0;
		char32_t cp = 0;
		char32_t minCp = 0;
		if ((b0 & 0xE0u) == 0xC0u)
		{
			len = 2;
			cp = b0 & 0x1Fu;
			minCp = 0x80;
		}
		else if ((b0 & 0xF0u) == 0xE0u)
		{
			len = 3;
			cp = b0 & 0x0Fu;
			minCp = 0x800;
		}
		else if ((b0 & 0xF8u) == 0xF0u)
		{
			len = 4;
			cp = b0 & 0x07u;
			minCp = 0x10000;
		}
		else
		{
			return std::nullopt;
		}
		if (text.size() - i < len)
			return std::nullopt;
		for (size_t k = 1; k < len; ++k)
		{
			const unsigned char b = byte(i + k);
			if ((b & 0xC0u) != 0x80u)
				return std::nullopt;
			cp = (cp << 6) | (b & 0x3Fu);
		}
		if (cp < minCp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
			return std::nullopt;
		*pos = i + len;
		return cp;
	}

	size_t CountCodePoints(std::string_view utf8)
	{
		size_t count = 0;
		for (char c : utf8)
		{
			if ((static_cast<unsigned char>(c) & 0xC0u) != 0x80u)
				++count;
		}
		return count;
	}

	std::string_view Truncate(std::string_view utf8, size_t maxCodePoints, size_t maxBytes)
	{
		size_t end = 0;
		size_t count = 0;
		while (end < utf8.size() && count < maxCodePoints)
		{
			size_t next = end + 1;
			while (next < utf8.size() && (static_cast<unsigned char>(utf8[next]) & 0xC0u) == 0x80u)
				++next;
			if (next > maxBytes)
				break;
			end = next;
			++count;
		}
		return utf8.substr(0, end);
	}

	size_t WordRuboutStart(std::string_view text, size_t cursor)
	{
		constexpr std::string_view kIdeographicSpace = "\xE3\x80\x80";
		size_t i = std::min(cursor, text.size());
		while (i > 0 && i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0u) == 0x80u)
			--i;
		const auto spaceBefore = [&](size_t end) -> size_t {
			if (end >= 1 && (text[end - 1] == ' ' || text[end - 1] == '\t'))
				return 1;
			if (end >= kIdeographicSpace.size() &&
			    text.substr(end - kIdeographicSpace.size(), kIdeographicSpace.size()) == kIdeographicSpace)
				return kIdeographicSpace.size();
			return 0;
		};
		while (const size_t n = spaceBefore(i))
			i -= n;
		while (i > 0 && !spaceBefore(i))
		{
			--i;
			while (i > 0 && (static_cast<unsigned char>(text[i]) & 0xC0u) == 0x80u)
				--i;
		}
		return i;
	}

	std::optional<std::string> Clean(std::string_view raw)
	{
		std::string out;
		out.reserve(std::min(raw.size(), kMaxMessageBytes));
		size_t pos = 0;
		size_t codePoints = 0;
		size_t combiningRun = 0;
		bool hadNonSpace = false;
		bool pendingSpace = false;

		while (pos < raw.size())
		{
			const auto cpOpt = DecodeUtf8(raw, &pos);
			if (!cpOpt)
			{
				++pos;
				continue;
			}
			const char32_t cp = *cpOpt;
			if (cp == '\n' || cp == '\r' || cp == '\t' || InRanges(kWhitespace, cp))
			{
				if (hadNonSpace)
					pendingSpace = true;
				combiningRun = 0;
				continue;
			}
			if (IsRemoved(cp))
				continue;
			if (InRanges(kCombining, cp))
			{
				if (!hadNonSpace || pendingSpace || combiningRun >= kMaxCombiningRun)
					continue;
				++combiningRun;
			}
			else
			{
				combiningRun = 0;
			}
			const size_t bytes = Utf8Length(cp);
			const size_t neededCp = pendingSpace ? 2u : 1u;
			const size_t neededBytes = pendingSpace ? (bytes + 1u) : bytes;
			if (codePoints + neededCp > kMaxMessageCodePoints || out.size() + neededBytes > kMaxMessageBytes)
				break;
			if (pendingSpace)
			{
				out.push_back(' ');
				++codePoints;
				pendingSpace = false;
			}
			AppendUtf8(&out, cp);
			++codePoints;
			hadNonSpace = true;
		}

		if (out.empty())
			return std::nullopt;
		return out;
	}
} // namespace ForGloryOnline::ChatText
