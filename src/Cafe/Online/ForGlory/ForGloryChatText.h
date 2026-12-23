// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace ForGloryOnline::ChatText
{
	inline constexpr size_t kMaxMessageCodePoints = 100;
	inline constexpr size_t kMaxMessageBytes = 400;
	inline constexpr size_t kMaxCombiningRun = 2;

	// Decodes one UTF-8 scalar value starting at *pos; advances *pos on success.
	std::optional<char32_t> DecodeUtf8(std::string_view text, size_t* pos);

	// Counts UTF-8 code points.
	size_t CountCodePoints(std::string_view utf8);

	// Returns prefix of utf8 limited by both code points and bytes on a valid UTF-8 boundary.
	std::string_view Truncate(std::string_view utf8, size_t maxCodePoints, size_t maxBytes);

	// Byte offset where Ctrl+W word rubout before cursor starts.
	size_t WordRuboutStart(std::string_view text, size_t cursor);

	// Sanitizes a chat line (strips controls/bidi/invisible chars, collapses whitespace, limits combining marks and length).
	// Returns std::nullopt if the cleaned message is empty.
	std::optional<std::string> Clean(std::string_view raw);
} // namespace ForGloryOnline::ChatText
