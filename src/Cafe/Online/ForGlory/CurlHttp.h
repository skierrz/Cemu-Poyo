// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Unified cross-platform libcurl HTTP/SSE/NDJSON transport for Windows, Linux, and macOS:
// ranked/telemetry/spectate RPCs, RoomWatch SSE streams, and chat commands / NDJSON streams.
// Security settings are non-negotiable and centralized here: endpoint gate, TLS certificate
// verification (native CA on Windows, system CA bundle on macOS/Linux), TLS 1.2 minimum,
// HTTPS-only off loopback, zero redirects, header secret wiping, and curl_multi_wakeup() cancel.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ForGloryOnline::CurlHttp
{
	using HeaderList = std::vector<std::pair<std::string, std::string>>;

	struct Request
	{
		std::string method = "POST";
		std::string url;
		std::string userAgent;
		// Not copied: must stay valid until Perform() returns. The body may be wiped from onBodySent on.
		std::string_view body;
		// A later header replaces an earlier one of the same name.
		// Headers with CR, LF or NUL, or a malformed name, are dropped.
		const HeaderList* headers = nullptr;
		uint32_t connectTimeoutMs = 3000u; // name lookup, TCP and TLS together
		uint32_t totalTimeoutMs = 0u;      // whole transfer; 0 = no limit
		uint32_t idleTimeoutMs = 0u;       // time without a received byte; 0 = no limit
		size_t maxBodyBytes = 262144u;     // rest is dropped, not an error; unused with onBody

		// All callbacks run on the thread in Perform().
		std::function<void()> onBodySent;
		// Final status, once the headers are complete. Return false to end there, without an error.
		std::function<bool(int status)> onResponse;
		// Body bytes as they arrive. When set, Response::body stays empty.
		// Return false to stop the transfer cleanly without setting an error.
		std::function<bool(std::string_view chunk)> onBody;
		// Polled about every 50 ms; return true to cancel.
		std::function<bool()> shouldAbort;
	};

	struct Response
	{
		int status = 0; // 0 = no status line came back
		std::string etag;
		std::string body;
		std::string error; // empty when the transfer ended cleanly
		bool cancelled = false;
	};

	// One transfer. Cancel() may come from any thread while the object lives, also before Perform().
	class Transfer
	{
	public:
		Transfer();
		~Transfer();
		Transfer(const Transfer&) = delete;
		Transfer& operator=(const Transfer&) = delete;

		Response Perform(const Request& req);
		void Cancel() noexcept;

	private:
		void* m_multi = nullptr; // CURLM
		std::atomic<bool> m_cancelled{ false };
	};
} // namespace ForGloryOnline::CurlHttp
