// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/ForGlory/CoreBackendRoomWatch.h"
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryChatCrypto.h"

#include <smash4_online/host.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#endif

namespace ForGloryOnline::CoreBackend
{
namespace
{
	constexpr uint64_t kAvailabilityPollIntervalMs = 2000u;
	constexpr uint32_t kAvailabilityHttpTimeoutMs = 4000u;
	constexpr int kMaxSseReconnectAttempts = 4;

	std::mutex g_availMtx;
	RoomWatchAvailability g_avail{};
	uint64_t g_availGen = 1ull;
	RoomWatchHttpGetSinkFn g_httpGetSinkForTest;

	std::mutex g_sseMtx;
	std::mutex g_sseHandleMtx;
	std::condition_variable g_sseStopCv;
	std::thread g_sseThread;
	std::atomic<bool> g_sseRunning{ false };
	std::atomic<bool> g_sseStopRequested{ false };
	uint64_t g_sseGen = 1ull;
	RoomWatchSseSinkFn g_sseSinkForTest;
#ifdef _WIN32
	HINTERNET g_activeSession = nullptr;
	HINTERNET g_activeConnect = nullptr;
	HINTERNET g_activeRequest = nullptr;
#endif

	bool IsSafeTokenAscii(std::string_view s, size_t maxLen) noexcept
	{
		if (s.empty() || s.size() > maxLen)
			return false;
		for (unsigned char c : s)
		{
			const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
			                (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == ':';
			if (!ok)
				return false;
		}
		return true;
	}

	std::string UrlEncodePathSegment(std::string_view raw)
	{
		return Detail::SpectateUrlEncodeQuery(raw);
	}

#ifdef _WIN32
	std::wstring Utf8ToWide(std::string_view s)
	{
		if (s.empty())
			return {};
		const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
		if (n <= 0)
			return {};
		std::wstring w(static_cast<size_t>(n), L'\0');
		::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
		return w;
	}

	void WipeWString(std::wstring& s) noexcept
	{
		if (!s.empty())
			ChatCrypto::Wipe(s.data(), s.size() * sizeof(wchar_t));
		s.clear();
	}

	struct CrackedRoomWatchUrl
	{
		std::wstring host;
		std::wstring target;
		INTERNET_PORT port = 443;
		bool isHttps = true;
	};

	std::optional<CrackedRoomWatchUrl> CrackAllowedRoomWatchUrl(const std::string& url)
	{
		if (!smash4_online::is_allowed_https_endpoint(url))
			return std::nullopt;
		const std::wstring wUrl = Utf8ToWide(url);
		URL_COMPONENTSW uc{};
		uc.dwStructSize = sizeof(uc);
		wchar_t hostBuf[256]{};
		wchar_t pathBuf[2048]{};
		wchar_t extraBuf[1024]{};
		uc.lpszHostName = hostBuf;
		uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
		uc.lpszUrlPath = pathBuf;
		uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
		uc.lpszExtraInfo = extraBuf;
		uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extraBuf));
		if (!::WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc) ||
		    (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS))
		{
			return std::nullopt;
		}
		CrackedRoomWatchUrl out{};
		out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
		out.target.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
		if (out.target.empty())
			out.target = L"/";
		if (uc.dwExtraInfoLength > 0u)
			out.target.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
		out.port = uc.nPort;
		out.isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
		return out;
	}

	void HardenRoomWatchWinHttpHandles(HINTERNET hSession, HINTERNET hReq, bool isHttps)
	{
		if (hSession && isHttps)
		{
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
			constexpr DWORD kTls13Flag = 0x00002000u;
#else
			constexpr DWORD kTls13Flag = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
			DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | kTls13Flag;
			if (!::WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos)))
			{
				protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
				(void)::WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
			}
		}
		if (hReq)
		{
			// Never follow HTTP 3xx redirects so X-Sm4shNet-PlayKey cannot leak to third parties.
			DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
			(void)::WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));
			DWORD disableFlags = WINHTTP_DISABLE_REDIRECTS;
			(void)::WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disableFlags, sizeof(disableFlags));
		}
	}

	void CloseActiveSseHandles() noexcept
	{
		HINTERNET hReq = nullptr;
		HINTERNET hConn = nullptr;
		HINTERNET hSess = nullptr;
		{
			std::lock_guard hlk(g_sseHandleMtx);
			hReq = g_activeRequest;
			hConn = g_activeConnect;
			hSess = g_activeSession;
			g_activeRequest = nullptr;
			g_activeConnect = nullptr;
			g_activeSession = nullptr;
		}
		if (hReq) ::WinHttpCloseHandle(hReq);
		if (hConn) ::WinHttpCloseHandle(hConn);
		if (hSess) ::WinHttpCloseHandle(hSess);
	}
#endif

	void SleepInterruptibleMs(int ms)
	{
		std::unique_lock lk(g_sseMtx);
		g_sseStopCv.wait_for(lk, std::chrono::milliseconds(ms), []() {
			return g_sseStopRequested.load(std::memory_order_acquire);
		});
	}
} // namespace

std::string BuildRoomWatchStreamUrl(std::string_view baseUrl,
                                    std::string_view streamId,
                                    std::string_view roomCode,
                                    uint32_t fromGame,
                                    uint32_t fromChunk)
{
	std::string base(baseUrl);
	while (!base.empty() && base.back() == '/')
		base.pop_back();
	if (base.empty() || !IsSafeTokenAscii(streamId, 96u) || !IsSafeTokenAscii(roomCode, 32u))
		return {};
	return base + "/v1/live/" + UrlEncodePathSegment(streamId) + "/watch?game=" +
	       std::to_string(fromGame) + "&chunk=" + std::to_string(fromChunk) +
	       "&code=" + UrlEncodePathSegment(roomCode) + "&room_watch=1";
}

std::string MapRoomWatchHttpErrorToUserMessage(uint32_t httpStatus,
                                               std::string_view bodyJson)
{
	if (httpStatus == 401u)
		return "Sign in again to watch room matches.";
	if (httpStatus == 404u)
		return "The room match already ended.";
	if (httpStatus == 403u)
	{
		if (bodyJson.find("playing") != std::string_view::npos)
			return "You are currently playing in this match.";
		if (bodyJson.find("member of this room") != std::string_view::npos ||
		    bodyJson.find("private_room_forbidden") != std::string_view::npos)
			return "You must be in this room to watch.";
		if (bodyJson.find("disabled") != std::string_view::npos ||
		    bodyJson.find("allow spectating") != std::string_view::npos ||
		    bodyJson.find("stream_forbidden") != std::string_view::npos)
			return "Spectating is disabled for this match.";
		return "Unable to watch this room match.";
	}
	if (httpStatus == 429u)
		return "Too many requests - please wait a moment.";
	return "Room Watch connection lost.";
}

void ClearRoomWatchAvailability()
{
	std::lock_guard lk(g_availMtx);
	++g_availGen;
	g_avail = {};
}

RoomWatchAvailability GetRoomWatchAvailability()
{
	std::lock_guard lk(g_availMtx);
	return g_avail;
}

void PollRoomWatchAvailability(const std::string& roomCode,
                               bool eligibleToPoll,
                               bool forceNow)
{
	if (ForGloryOnline::CoreBackend::IsOfflineOnlyLaunch() ||
	    ForGloryOnline::CoreBackend::IsTrainingModpackLaunch())
	{
		ClearRoomWatchAvailability();
		return;
	}
	const std::string cleanCode = Detail::TrimAscii(roomCode);
	if (!eligibleToPoll || !IsSafeTokenAscii(cleanCode, 32u))
	{
		ClearRoomWatchAvailability();
		return;
	}

	const uint64_t nowMs = Detail::MonotonicNowMs();
	uint64_t gen = 0ull;
	RoomWatchHttpGetSinkFn testSink;
	{
		std::lock_guard lk(g_availMtx);
		if (g_avail.roomCode != cleanCode)
		{
			++g_availGen;
			g_avail = {};
			g_avail.roomCode = cleanCode;
		}
		if (g_avail.inFlight)
			return;
		if (!forceNow && g_avail.checked && nowMs >= g_avail.checkedAtMs &&
		    (nowMs - g_avail.checkedAtMs) < kAvailabilityPollIntervalMs)
		{
			return;
		}
		g_avail.inFlight = true;
		gen = g_availGen;
		testSink = g_httpGetSinkForTest;
	}

	std::string baseUrl;
	std::vector<std::pair<std::string, std::string>> headers;
	{
		std::lock_guard lk(Detail::g_mtx);
		baseUrl = Detail::ResolveSpectateApiBaseUrlLocked();
		headers = Detail::BuildSpectateAuthHeadersLocked(/*isPost=*/false);
	}
	if (baseUrl.empty() && !testSink)
	{
		std::lock_guard lk(g_availMtx);
		if (gen == g_availGen)
		{
			g_avail.inFlight = false;
			g_avail.checked = true;
			g_avail.checkedAtMs = nowMs;
			g_avail.inGame = false;
			g_avail.roomWatchEnabled = false;
			g_avail.streamId.clear();
		}
		return;
	}
	if (baseUrl.empty())
		baseUrl = "https://4glory.gg";

	const std::string url = baseUrl + "/v1/rooms/" + UrlEncodePathSegment(cleanCode);
	auto onResp = [gen, cleanCode](smash4_online::HttpPostResponse resp) {
		const uint64_t doneMs = Detail::MonotonicNowMs();
		std::lock_guard lk(g_availMtx);
		if (gen != g_availGen || g_avail.roomCode != cleanCode)
			return;
		g_avail.inFlight = false;
		g_avail.checked = true;
		g_avail.checkedAtMs = doneMs;
		g_avail.httpStatus = static_cast<uint32_t>(std::max(0, resp.http_status));
		if (resp.transport_ok && resp.http_status == 200)
		{
			smash4_online::RoomDetailSnapshot parsed{};
			if (smash4_online::parse_room_detail_json(resp.body, parsed))
			{
				g_avail.inGame = parsed.in_game;
				g_avail.roomWatchEnabled = parsed.room_watch_enabled;
				g_avail.streamId = parsed.stream_id;
				g_avail.manifestSha256 = parsed.manifest_sha256;
				g_avail.deniedReason.clear();
				if (parsed.in_game && !parsed.room_watch_enabled)
					g_avail.deniedReason = "Spectating is disabled for this match.";
				return;
			}
		}
		g_avail.inGame = false;
		g_avail.roomWatchEnabled = false;
		g_avail.streamId.clear();
		if (resp.http_status == 401 || resp.http_status == 403)
			g_avail.deniedReason = MapRoomWatchHttpErrorToUserMessage(static_cast<uint32_t>(resp.http_status), resp.body);
		else
			g_avail.deniedReason.clear();
	};

	if (testSink)
	{
		testSink(url, headers, std::move(onResp));
	}
	else
	{
		Detail::EnqueueHttpRequestAsync(
			"GET", url, {}, std::move(headers), std::move(onResp), kAvailabilityHttpTimeoutMs);
	}
}

void StopRoomWatchStream()
{
	std::thread toJoin;
	{
		std::lock_guard lk(g_sseMtx);
		++g_sseGen;
		g_sseStopRequested.store(true, std::memory_order_release);
		toJoin = std::move(g_sseThread);
	}
	g_sseStopCv.notify_all();
#ifdef _WIN32
	CloseActiveSseHandles();
#endif
	if (toJoin.joinable())
	{
		if (toJoin.get_id() == std::this_thread::get_id())
			toJoin.detach();
		else
			toJoin.join();
	}
	g_sseRunning.store(false, std::memory_order_release);
}

bool IsRoomWatchStreamRunning() noexcept
{
	return g_sseRunning.load(std::memory_order_acquire);
}

bool StartRoomWatchStream(const std::string& roomCode,
                          const std::string& streamId,
                          RoomWatchStreamCallbacks callbacks)
{
	const std::string cleanCode = Detail::TrimAscii(roomCode);
	const std::string cleanStream = Detail::TrimAscii(streamId);
	if (!IsSafeTokenAscii(cleanCode, 32u) || !IsSafeTokenAscii(cleanStream, 96u))
		return false;

	StopRoomWatchStream();

	std::string baseUrl;
	std::vector<std::pair<std::string, std::string>> baseHeaders;
	{
		std::lock_guard lk(Detail::g_mtx);
		baseUrl = Detail::ResolveSpectateApiBaseUrlLocked();
		baseHeaders = Detail::BuildSpectateAuthHeadersLocked(/*isPost=*/false);
	}
	RoomWatchSseSinkFn testSink;
	{
		std::lock_guard lk(g_sseMtx);
		testSink = g_sseSinkForTest;
	}
	if (baseUrl.empty() && !testSink)
		return false;
	if (baseUrl.empty())
		baseUrl = "https://4glory.gg";

	// Build SSE-specific headers (replace Accept with text/event-stream, keep auth headers).
	std::vector<std::pair<std::string, std::string>> sseHeaders;
	sseHeaders.reserve(baseHeaders.size() + 2u);
	sseHeaders.emplace_back("Accept", "text/event-stream");
	sseHeaders.emplace_back("Cache-Control", "no-cache");
	for (const auto& kv : baseHeaders)
	{
		if (kv.first == "Accept" || kv.first == "Content-Type")
			continue;
		sseHeaders.push_back(kv);
	}

	uint64_t myGen = 0ull;
	{
		std::lock_guard lk(g_sseMtx);
		g_sseStopRequested.store(false, std::memory_order_release);
		g_sseRunning.store(true, std::memory_order_release);
		myGen = ++g_sseGen;

		g_sseThread = std::thread([myGen, baseUrl, cleanCode, cleanStream, sseHeaders = std::move(sseHeaders),
		                           callbacks = std::move(callbacks), testSink = std::move(testSink)]() mutable {
			uint32_t resumeGame = 0u;
			uint32_t resumeChunk = 0u;
			bool streamOver = false;
			bool fatalError = false;
			int reconnectAttempt = 0;

			while (!g_sseStopRequested.load(std::memory_order_acquire) && !streamOver && !fatalError)
			{
				const std::string url = BuildRoomWatchStreamUrl(baseUrl, cleanStream, cleanCode, resumeGame, resumeChunk);
				if (url.empty())
				{
					fatalError = true;
					if (callbacks.onError)
						callbacks.onError(0u, "Invalid Room Watch stream URL.", true);
					break;
				}

				smash4_online::SpectateSseParser parser;
				std::vector<smash4_online::SpectateSseEvent> parsedEvents;
				bool connectedThisPass = false;
				uint32_t httpStatus = 0u;
				std::string statusBody;

				auto feedBytes = [&](std::string_view bytes) -> bool {
					if (g_sseStopRequested.load(std::memory_order_acquire))
						return false;
					parsedEvents.clear();
					std::string parseErr;
					if (!parser.feed(bytes, parsedEvents, &parseErr))
					{
						fatalError = true;
						if (callbacks.onError)
							callbacks.onError(200u, "Room Watch stream decode error.", true);
						return false;
					}
					for (const auto& ev : parsedEvents)
					{
						if (ev.kind == smash4_online::SpectateSseEventKind::kIgnored)
							continue;
						if (ev.kind == smash4_online::SpectateSseEventKind::kGame && ev.game_number > 0u)
						{
							resumeGame = ev.game_number;
							resumeChunk = 0u;
						}
						else if (ev.kind == smash4_online::SpectateSseEventKind::kChunk)
						{
							if (ev.game_number > 0u)
								resumeGame = ev.game_number;
							if (ev.has_chunk_seq)
								resumeChunk = ev.chunk_seq + 1u;
						}
						else if (ev.kind == smash4_online::SpectateSseEventKind::kOver)
						{
							streamOver = true;
						}
						if (callbacks.onEvent)
							callbacks.onEvent(ev);
						if (streamOver || g_sseStopRequested.load(std::memory_order_acquire))
							return false;
					}
					return true;
				};

				if (testSink)
				{
					testSink(
						url,
						sseHeaders,
						feedBytes,
						[&](uint32_t st, const std::string& body) {
							httpStatus = st;
							statusBody = body;
							if (st == 200u)
							{
								connectedThisPass = true;
								reconnectAttempt = 0;
							}
						},
						g_sseStopRequested);
				}
				else
				{
#ifdef _WIN32
					const auto parsed = CrackAllowedRoomWatchUrl(url);
					if (!parsed)
					{
						fatalError = true;
						if (callbacks.onError)
							callbacks.onError(0u, "Room Watch endpoint blocked by HTTPS policy.", true);
						break;
					}
					const std::wstring ua = L"4Glory-RoomWatch/1.0";
					HINTERNET hSession = ::WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
						WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
					HINTERNET hConnect = hSession
						? ::WinHttpConnect(hSession, parsed->host.c_str(), parsed->port, 0)
						: nullptr;
					const DWORD reqFlags = parsed->isHttps ? WINHTTP_FLAG_SECURE : 0u;
					HINTERNET hReq = hConnect
						? ::WinHttpOpenRequest(hConnect, L"GET", parsed->target.c_str(),
							nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags)
						: nullptr;
					{
						std::lock_guard hlk(g_sseHandleMtx);
						if (g_sseStopRequested.load(std::memory_order_acquire))
						{
							if (hReq) ::WinHttpCloseHandle(hReq);
							if (hConnect) ::WinHttpCloseHandle(hConnect);
							if (hSession) ::WinHttpCloseHandle(hSession);
							break;
						}
						g_activeSession = hSession;
						g_activeConnect = hConnect;
						g_activeRequest = hReq;
					}

					if (hReq)
					{
						HardenRoomWatchWinHttpHandles(hSession, hReq, parsed->isHttps);
						// 3s resolve/connect, 5s send, 45s receive timeout (3x accounts 15s SSE keepalive)
						// so idle live games never churn while dead links recover cleanly.
						(void)::WinHttpSetTimeouts(hReq, 3000, 3000, 5000, 45000);

						std::wstring hdrBlock;
						for (const auto& kv : sseHeaders)
						{
							hdrBlock += Utf8ToWide(kv.first);
							hdrBlock += L": ";
							hdrBlock += Utf8ToWide(kv.second);
							hdrBlock += L"\r\n";
						}
						const BOOL sent = ::WinHttpSendRequest(
							hReq,
							hdrBlock.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdrBlock.c_str(),
							hdrBlock.empty() ? 0u : static_cast<DWORD>(hdrBlock.size()),
							WINHTTP_NO_REQUEST_DATA, 0u, 0u, 0u);
						WipeWString(hdrBlock);

						if (sent && ::WinHttpReceiveResponse(hReq, nullptr))
						{
							DWORD sc = 0u;
							DWORD scSz = sizeof(sc);
							if (::WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
								WINHTTP_HEADER_NAME_BY_INDEX, &sc, &scSz, WINHTTP_NO_HEADER_INDEX))
							{
								httpStatus = static_cast<uint32_t>(sc);
								if (httpStatus == 200u)
								{
									connectedThisPass = true;
									reconnectAttempt = 0;
									char chunk[4096]{};
									while (!g_sseStopRequested.load(std::memory_order_acquire))
									{
										// Strict G8.16 WinHTTP streaming discipline: query available bytes,
										// break cleanly on avail == 0 EOF, and clamp WinHttpReadData.
										DWORD avail = 0u;
										if (!::WinHttpQueryDataAvailable(hReq, &avail))
											break;
										if (avail == 0u)
											break;
										if (g_sseStopRequested.load(std::memory_order_acquire))
											break;
										const DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(chunk)));
										DWORD got = 0u;
										if (!::WinHttpReadData(hReq, chunk, toRead, &got))
											break;
										if (got == 0u)
											break;
										if (!feedBytes(std::string_view(chunk, static_cast<size_t>(got))))
											break;
									}
								}
								else
								{
									// Bounded error body read (<= 1 KiB) for clear user-facing error classification.
									char errBuf[1024]{};
									DWORD avail = 0u;
									do
									{
										if (!::WinHttpQueryDataAvailable(hReq, &avail))
											break;
										if (avail == 0u)
											break;
										const DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(errBuf)));
										DWORD got = 0u;
										if (::WinHttpReadData(hReq, errBuf, toRead, &got) && got > 0u)
											statusBody.assign(errBuf, static_cast<size_t>(got));
									} while (false);
								}
							}
						}
					}
					CloseActiveSseHandles();
#else
					fatalError = true;
					if (callbacks.onError)
						callbacks.onError(0u, "In-process Room Watch SSE transport is unavailable on this platform.", true);
					break;
#endif
				}

				if (g_sseStopRequested.load(std::memory_order_acquire) || streamOver || fatalError)
					break;

				if (httpStatus == 401u || httpStatus == 403u || httpStatus == 404u)
				{
					fatalError = true;
					if (callbacks.onError)
						callbacks.onError(httpStatus, MapRoomWatchHttpErrorToUserMessage(httpStatus, statusBody), true);
					break;
				}

				++reconnectAttempt;
				if (reconnectAttempt > kMaxSseReconnectAttempts)
				{
					fatalError = true;
					if (callbacks.onError)
						callbacks.onError(httpStatus, MapRoomWatchHttpErrorToUserMessage(httpStatus, statusBody), true);
					break;
				}
				const int backoffMs = connectedThisPass ? 500 : (1000 << std::min(reconnectAttempt - 1, 2));
				SleepInterruptibleMs(backoffMs);
			}

			// Clear any auth secrets copied into thread closure.
			for (auto& kv : sseHeaders)
			{
				if (!kv.second.empty())
					ChatCrypto::Wipe(kv.second.data(), kv.second.size());
			}
			{
				std::lock_guard lk(g_sseMtx);
				if (myGen == g_sseGen)
					g_sseRunning.store(false, std::memory_order_release);
			}
			if (callbacks.onClosed)
				callbacks.onClosed();
		});
	}
	return true;
}

void ShutdownRoomWatch()
{
	StopRoomWatchStream();
	ClearRoomWatchAvailability();
}

void SetRoomWatchHttpGetSinkForTest(RoomWatchHttpGetSinkFn sink)
{
	std::lock_guard lk(g_availMtx);
	g_httpGetSinkForTest = std::move(sink);
}

void SetRoomWatchSseSinkForTest(RoomWatchSseSinkFn sink)
{
	std::lock_guard lk(g_sseMtx);
	g_sseSinkForTest = std::move(sink);
}

} // namespace ForGloryOnline::CoreBackend
