// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/ForGlory/CoreBackendRoomWatch.h"
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CurlHttp.h"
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
	CurlHttp::Transfer* g_activeSseTransfer = nullptr;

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

	void CancelActiveSseTransfer() noexcept
	{
		std::lock_guard hlk(g_sseHandleMtx);
		if (g_activeSseTransfer)
			g_activeSseTransfer->Cancel();
	}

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
	CancelActiveSseTransfer();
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
					if (!smash4_online::is_allowed_https_endpoint(url))
					{
						fatalError = true;
						if (callbacks.onError)
							callbacks.onError(0u, "Room Watch endpoint blocked by HTTPS policy.", true);
						break;
					}

					CurlHttp::Request req{};
					req.method = "GET";
					req.url = url;
					req.userAgent = "4Glory-RoomWatch/1.0";
					req.headers = &sseHeaders;
					req.connectTimeoutMs = 3000u;
					// 45s idle receive timeout (3x accounts 15s SSE keepalive) so idle live games
					// never churn while dead links recover cleanly across all platforms.
					req.idleTimeoutMs = 45000u;
					req.shouldAbort = []() { return g_sseStopRequested.load(std::memory_order_acquire); };
					req.onResponse = [&](int status) {
						httpStatus = static_cast<uint32_t>(std::max(0, status));
						if (httpStatus == 200u)
						{
							connectedThisPass = true;
							reconnectAttempt = 0;
						}
						return true;
					};
					req.onBody = [&](std::string_view chunk) -> bool {
						if (httpStatus == 200u)
							return feedBytes(chunk);
						// Bounded error body read (<= 1 KiB) for clear user-facing error classification.
						if (statusBody.size() < 1024u)
						{
							const size_t room = 1024u - statusBody.size();
							statusBody.append(chunk.substr(0u, room));
						}
						return statusBody.size() < 1024u;
					};

					CurlHttp::Transfer transfer;
					{
						std::lock_guard hlk(g_sseHandleMtx);
						if (g_sseStopRequested.load(std::memory_order_acquire))
							break;
						g_activeSseTransfer = &transfer;
					}
					(void)transfer.Perform(req);
					{
						std::lock_guard hlk(g_sseHandleMtx);
						g_activeSseTransfer = nullptr;
					}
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
