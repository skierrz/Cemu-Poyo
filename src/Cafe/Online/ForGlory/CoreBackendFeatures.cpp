#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryChatClient.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/spectate_stream.h"

#include <picojson.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#endif

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		LocalStageSetupState g_stage{};

		uint64_t g_chatSerial = 0u;
		uint64_t g_nextChatMsgId = 1u;
		uint64_t g_chatLastMessageMs = 0u;
		std::vector<BrawlOnlineCore::ChatMessageView> g_chatLines;
		std::atomic<bool> g_localChatDisabled{ false };
		std::array<bool, 4> g_peerChatDisabledSlot{};
		std::array<std::string, 4> g_peerChatDisabledName{};
		bool g_qcOnCss = false;
		std::vector<std::string> g_qcPhrases;

		bool g_rankedSetOver = false;
		std::string g_rankedEndNotice;
		std::string g_rankedMatchId;
		int g_rankedLocalSlot = 0;
		bool g_rankedEnteredStageSelect = false;
		bool g_rankedAbortReported = false;
		BrawlOnlineCore::RankedRankInfo g_rankedRankInfo{};

		struct RankedLocalBo3Tracker
		{
			std::array<uint8_t, 2> wins{};
			uint32_t recordedGamesMask = 0u;

			void Reset() noexcept
			{
				wins = { 0u, 0u };
				recordedGamesMask = 0u;
			}

			bool RecordNormalWinAndCheckDecided(uint32_t gameIndex, uint8_t winnerSlot) noexcept
			{
				if (winnerSlot >= 2u)
					return false;
				const uint32_t bit = (gameIndex >= 1u && gameIndex <= 31u)
					? (1u << gameIndex)
					: 0u;
				if (bit != 0u)
				{
					if ((recordedGamesMask & bit) != 0u)
						return wins[0] >= 2u || wins[1] >= 2u;
					recordedGamesMask |= bit;
				}
				++wins[winnerSlot];
				return wins[0] >= 2u || wins[1] >= 2u;
			}
		};
		RankedLocalBo3Tracker g_rankedLocalBo3{};

		namespace
		{
			struct HttpRespEx
			{
				smash4_online::HttpPostResponse base{};
				std::string etag;
			};

			struct PendingHttpJob
			{
				std::string method;
				std::string url;
				std::string bodyJson;
				std::vector<std::pair<std::string, std::string>> headers;
				std::function<void(smash4_online::HttpPostResponse)> cb;
				std::function<void(HttpRespEx)> cbEx;
				uint32_t timeoutMs = 5000u;
			};

			std::mutex g_httpMtx;
			std::condition_variable g_httpCv;
			std::deque<PendingHttpJob> g_httpQueue;
			bool g_httpStop = false;
			std::atomic<bool> g_httpStoppingFast{ false };
			std::thread g_httpWorker;
#if defined(_WIN32)
			std::mutex g_httpHandleMtx;
			HINTERNET g_activeHttpSession = nullptr;
			HINTERNET g_activeHttpConnect = nullptr;
			HINTERNET g_activeHttpRequest = nullptr;
			bool g_activeHttpAllowCancelOnStop = true;
#endif
			std::mutex g_telemetryTestSinkMtx;
			MatchTelemetryTestSinkFn g_telemetryTestSink;

			smash4_online::OfficialRulesetsBundle g_officialRulesets =
				smash4_online::default_official_rulesets_bundle();
			std::string g_officialRulesetsEtag;
			bool g_officialRulesetsFetchInFlight = false;
		} // anonymous namespace

		std::string g_serverMinOnlineVersion;
		std::string g_serverLatestVersion;
		std::string g_mmRequiredUpdateVersion;
		bool g_serverMaintenanceActive = false;
		std::string g_serverMaintenanceMessage;
		std::string g_serverMaintenanceEta;
		bool g_mmMaintenanceActive = false;
		std::string g_mmMaintenanceEta;
		bool g_serverStatusFetchInFlight = false;
		ServerStatusPollClock g_serverStatusPollClock{};
		std::function<void()> g_cleanCloseCallback;

		namespace
		{

			bool IsLoopbackHostName(std::string_view raw) noexcept
			{
				std::string s = TrimAscii(raw);
				for (char& c : s)
					c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
				return s == "127.0.0.1" || s == "::1" || s == "[::1]" || s == "localhost";
			}

			bool IsLoopbackHttpUrl(std::string_view raw) noexcept
			{
				std::string s = TrimAscii(raw);
				for (char& c : s)
					c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
				std::string_view rest = s;
				if (rest.rfind("http://", 0) == 0)
					rest.remove_prefix(7u);
				else if (rest.rfind("https://", 0) == 0)
					rest.remove_prefix(8u);
				else
					return false;
				auto hasHostBoundary = [](std::string_view sv, std::string_view host) noexcept -> bool {
					if (sv.size() < host.size() || sv.substr(0, host.size()) != host)
						return false;
					if (sv.size() == host.size())
						return true;
					const char next = sv[host.size()];
					return next == ':' || next == '/';
				};
				return hasHostBoundary(rest, "127.0.0.1") ||
				       hasHostBoundary(rest, "localhost") ||
				       hasHostBoundary(rest, "[::1]");
			}

			std::string UrlEncodeQuery(std::string_view raw)
			{
				static constexpr char kHex[] = "0123456789ABCDEF";
				std::string out;
				out.reserve(raw.size() + 16u);
				for (unsigned char c : raw)
				{
					const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
						(c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
					if (safe)
					{
						out.push_back(static_cast<char>(c));
					}
					else
					{
						out.push_back('%');
						out.push_back(kHex[(c >> 4) & 0xFu]);
						out.push_back(kHex[c & 0xFu]);
					}
				}
				return out;
			}

			HttpRespEx ExecuteHttpSync(const PendingHttpJob& job)
			{
				HttpRespEx out{};
				auto& resp = out.base;
#if defined(_WIN32)
				auto utf8ToWide = [](const std::string& s) -> std::wstring {
					if (s.empty())
						return {};
					const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
					if (n <= 0)
						return {};
					std::wstring w(static_cast<size_t>(n), L'\0');
					::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
					return w;
				};
				auto wideToUtf8 = [](const std::wstring& w) -> std::string {
					if (w.empty())
						return {};
					const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
					if (n <= 0)
						return {};
					std::string s(static_cast<size_t>(n), '\0');
					::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
					return s;
				};

				if (!smash4_online::is_allowed_https_endpoint(job.url))
				{
					EmitLog("[ForGlory:Ranked] HTTP blocked (non-https non-loopback url): " + job.url);
					resp.error = "disallowed non-https ranked url";
					return out;
				}
				const std::wstring wUrl = utf8ToWide(job.url);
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
					resp.error = "invalid ranked http url";
					return out;
				}
				const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
				std::wstring target(uc.lpszUrlPath, uc.dwUrlPathLength);
				if (target.empty())
					target = L"/";
				if (uc.dwExtraInfoLength > 0u)
					target.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);

				const std::wstring ua = BuildHttpUserAgentWide();
				HINTERNET hSession = ::WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
					WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
				if (!hSession)
				{
					resp.error = "WinHttpOpen failed";
					return out;
				}
				HINTERNET hConnect = ::WinHttpConnect(hSession, host.c_str(), uc.nPort, 0);
				if (!hConnect)
				{
					::WinHttpCloseHandle(hSession);
					resp.error = "WinHttpConnect failed";
					return out;
				}
				const std::wstring wMethod = utf8ToWide(job.method.empty() ? std::string("POST") : job.method);
				const DWORD reqFlags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0u;
				HINTERNET hReq = ::WinHttpOpenRequest(hConnect, wMethod.c_str(), target.c_str(),
					nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
				if (!hReq)
				{
					::WinHttpCloseHandle(hConnect);
					::WinHttpCloseHandle(hSession);
					resp.error = "WinHttpOpenRequest failed";
					return out;
				}
				const bool isFlushPost = (job.method == "POST" && job.timeoutMs <= 2500u);
				const DWORD reqTimeoutMs = static_cast<DWORD>(std::clamp<uint32_t>(job.timeoutMs, 500u, 15000u));
				const DWORD connTimeoutMs = std::min<DWORD>(
					reqTimeoutMs,
					g_httpStoppingFast.load(std::memory_order_acquire) ? 800u : 3000u);
				(void)::WinHttpSetTimeouts(hReq, connTimeoutMs, connTimeoutMs, reqTimeoutMs, reqTimeoutMs);
				for (const auto& [k, v] : job.headers)
				{
					const std::wstring line = utf8ToWide(k + ": " + v + "\r\n");
					(void)::WinHttpAddRequestHeaders(hReq, line.c_str(), static_cast<DWORD>(line.size()),
						WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
				}

				{
					std::lock_guard hlk(g_httpHandleMtx);
					if (g_httpStoppingFast.load(std::memory_order_acquire) && !isFlushPost)
					{
						::WinHttpCloseHandle(hReq);
						::WinHttpCloseHandle(hConnect);
						::WinHttpCloseHandle(hSession);
						resp.error = "http worker stopping";
						return out;
					}
					g_activeHttpSession = hSession;
					g_activeHttpConnect = hConnect;
					g_activeHttpRequest = hReq;
					g_activeHttpAllowCancelOnStop = !isFlushPost;
				}

				const DWORD bodyLen = static_cast<DWORD>(job.bodyJson.size());
				LPVOID bodyPtr = bodyLen > 0u
					? const_cast<char*>(job.bodyJson.data())
					: WINHTTP_NO_REQUEST_DATA;
				BOOL ok = ::WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
					bodyPtr, bodyLen, bodyLen, 0);
				if (ok)
					ok = ::WinHttpReceiveResponse(hReq, nullptr);
				if (!ok)
				{
					resp.error = "WinHttp request failed (" + std::to_string(::GetLastError()) + ")";
				}
				else
				{
					DWORD statusCode = 0u;
					DWORD statusSize = sizeof(statusCode);
					if (::WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
						WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX))
					{
						resp.transport_ok = true;
						resp.http_status = static_cast<int>(statusCode);
					}
					wchar_t etagBuf[256]{};
					DWORD etagBytes = sizeof(etagBuf);
					if (::WinHttpQueryHeaders(hReq, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX,
						etagBuf, &etagBytes, WINHTTP_NO_HEADER_INDEX) && etagBytes > 0u)
					{
						out.etag = TrimAscii(wideToUtf8(std::wstring(etagBuf, etagBytes / sizeof(wchar_t))));
					}
					constexpr size_t kMaxRespBytes = 262144u;
					for (;;)
					{
						if (g_httpStoppingFast.load(std::memory_order_acquire) && !isFlushPost)
							break;
						DWORD avail = 0u;
						if (!::WinHttpQueryDataAvailable(hReq, &avail) || avail == 0u)
							break;
						if (resp.body.size() >= kMaxRespBytes)
							break;
						const DWORD toRead = static_cast<DWORD>(
							std::min<size_t>(avail, kMaxRespBytes - resp.body.size()));
						const size_t prev = resp.body.size();
						resp.body.resize(prev + toRead);
						DWORD got = 0u;
						if (!::WinHttpReadData(hReq, resp.body.data() + prev, toRead, &got) || got == 0u)
						{
							resp.body.resize(prev);
							break;
						}
						resp.body.resize(prev + got);
					}
				}
				{
					std::lock_guard hlk(g_httpHandleMtx);
					if (g_activeHttpRequest)
					{
						::WinHttpCloseHandle(g_activeHttpRequest);
						g_activeHttpRequest = nullptr;
					}
					if (g_activeHttpConnect)
					{
						::WinHttpCloseHandle(g_activeHttpConnect);
						g_activeHttpConnect = nullptr;
					}
					if (g_activeHttpSession)
					{
						::WinHttpCloseHandle(g_activeHttpSession);
						g_activeHttpSession = nullptr;
					}
					g_activeHttpAllowCancelOnStop = true;
				}
#else
				(void)job;
				resp.error = "http worker unsupported on this platform";
#endif
				return out;
			}

			void HttpWorkerLoop()
			{
				for (;;)
				{
					PendingHttpJob job{};
					{
						std::unique_lock lk(g_httpMtx);
						g_httpCv.wait(lk, [] { return g_httpStop || !g_httpQueue.empty(); });
						if (g_httpStop && g_httpQueue.empty())
							return;
						job = std::move(g_httpQueue.front());
						g_httpQueue.pop_front();
					}
					const auto respEx = ExecuteHttpSync(job);
					if (job.cbEx)
						job.cbEx(respEx);
					else if (job.cb)
						job.cb(respEx.base);
				}
			}

			std::string ResolveRankedApiBaseUrlLocked()
			{
				std::string url;
				bool explicitEnv = false;
				auto takeEnv = [&](const char* val) {
					if (!url.empty() || !val || !val[0])
						return;
					const std::string trimmed = TrimAscii(val);
					if (!trimmed.empty())
					{
						url = trimmed;
						explicitEnv = true;
					}
				};
				takeEnv(LookupEnv4Glory("RANKED_API_URL"));
				takeEnv(LookupEnvExact("RANKED_API_URL"));
				takeEnv(LookupEnv4Glory("ACCOUNTS_URL"));
				takeEnv(LookupEnvExact("ACCOUNTS_URL"));
				takeEnv(LookupEnvExact("BRAWLONLINE_ACCOUNTS_URL"));
				takeEnv(LookupEnvExact("CEMU_BRAWL_ONLINE_ACCOUNTS_URL"));
				if (url.empty() && g_accountsUrlExplicit)
					url = TrimAscii(g_accountsUrl);
				if (url.empty())
					url = kDefaultAccountsUrl;
				while (!url.empty() && url.back() == '/')
					url.pop_back();
				// Never contact a non-loopback production accounts/telemetry server when connected to
				// a local loopback MM sandbox (127.0.0.1 / localhost / ::1), even if Init() or
				// online.json supplied default "https://4glory.gg", unless explicitly forced via env.
				if (IsLoopbackHostName(g_mmHost) && !explicitEnv && !IsLoopbackHttpUrl(url))
					return {};
				return url;
			}

			std::vector<std::pair<std::string, std::string>> BuildRankedHeadersLocked(bool isPost)
			{
				std::vector<std::pair<std::string, std::string>> hdrs;
				hdrs.emplace_back("Accept", "application/json");
				if (isPost)
					hdrs.emplace_back("Content-Type", "application/json");
				if (!g_userIdentity.uid_str.empty())
					hdrs.emplace_back("X-Sm4shNet-Uid", g_userIdentity.uid_str);
				if (!g_userIdentity.play_key.empty())
					hdrs.emplace_back("X-Sm4shNet-PlayKey", g_userIdentity.play_key);
				return hdrs;
			}

			void ScheduleRankedResultFetch(const std::string& baseUrl,
			                               const std::string& matchId,
			                               const std::string& uid,
			                               const std::string& playKey,
			                               std::vector<std::pair<std::string, std::string>> headers)
			{
				if (baseUrl.empty() || matchId.empty() || uid.empty())
					return;
				std::string url = baseUrl + "/v1/ranked/result?matchId=" + UrlEncodeQuery(matchId) +
					"&uid=" + UrlEncodeQuery(uid);
				if (!playKey.empty())
					url += "&playKey=" + UrlEncodeQuery(playKey);
				EnqueueHttpRequestAsync("GET", std::move(url), {}, std::move(headers),
					[](smash4_online::HttpPostResponse resp) {
						if (!resp.transport_ok || resp.http_status < 200 || resp.http_status >= 300 || resp.body.empty())
							return;
						picojson::value v;
						if (!Hygiene::ValidateJsonNestingDepth(resp.body) ||
						    !picojson::parse(v, resp.body).empty() || !v.is<picojson::object>())
							return;
						const auto& o = v.get<picojson::object>();
						const auto itSettled = o.find("settled");
						if (itSettled == o.end() || !itSettled->second.is<bool>() || !itSettled->second.get<bool>())
							return;
						float ratingAfter = 0.0f;
						bool hasRating = false;
						if (auto it = o.find("ratingAfter"); it != o.end() && it->second.is<double>())
						{
							ratingAfter = static_cast<float>(it->second.get<double>());
							hasRating = true;
						}
						float delta = 0.0f;
						bool hasDelta = false;
						if (auto it = o.find("delta"); it != o.end() && it->second.is<double>())
						{
							delta = static_cast<float>(it->second.get<double>());
							hasDelta = true;
						}
						std::lock_guard lk(g_mtx);
						if (hasRating)
						{
							g_rankedRankInfo.state = 2u;
							g_rankedRankInfo.rating = ratingAfter;
							g_rankedRankInfo.setsPlayed = std::max<uint32_t>(1u, g_rankedRankInfo.setsPlayed + 1u);
							g_rankedRankInfo.hasChange = hasDelta;
							g_rankedRankInfo.change = delta;
						}
						g_rankedSetOver = true;
					});
			}

			void HandleRankedReportResponseImpl(const std::string& baseUrl,
			                                    const std::string& matchId,
			                                    const std::string& uid,
			                                    const std::string& playKey,
			                                    const std::vector<std::pair<std::string, std::string>>& getHeaders,
			                                    const smash4_online::HttpPostResponse& resp)
			{
				if (!resp.transport_ok || resp.http_status < 200 || resp.http_status >= 300)
				{
					EmitLog("[ForGlory:Ranked] report HTTP failed status=" + std::to_string(resp.http_status) +
						(resp.error.empty() ? std::string{} : (" err=" + resp.error)));
					return;
				}
				picojson::value v;
				if (!Hygiene::ValidateJsonNestingDepth(resp.body) ||
				    !picojson::parse(v, resp.body).empty() || !v.is<picojson::object>())
					return;
				const auto& o = v.get<picojson::object>();
				std::string status;
				if (auto it = o.find("status"); it != o.end() && it->second.is<std::string>())
					status = it->second.get<std::string>();
				const bool ended = IsTerminalRankedReportStatus(status);
				if (ended)
				{
					{
						std::lock_guard lk(g_mtx);
						g_rankedSetOver = true;
						g_rankedAbortReported = true;
						if (status == "COMPLETE" || status == "SETTLED")
							g_rankedEndNotice = "Ranked set complete";
						else if (status == "ABANDONED")
							g_rankedEndNotice = "Ranked set ended (opponent left)";
						else
							g_rankedEndNotice = "Ranked set ended (" + status + ")";
					}
					ScheduleRankedResultFetch(baseUrl, matchId, uid, playKey, getHeaders);
				}
			}
		} // namespace

		void HandleRankedReportResponse(const std::string& baseUrl,
		                                const std::string& matchId,
		                                const std::string& uid,
		                                const std::string& playKey,
		                                const std::vector<std::pair<std::string, std::string>>& getHeaders,
		                                const smash4_online::HttpPostResponse& resp)
		{
			HandleRankedReportResponseImpl(baseUrl, matchId, uid, playKey, getHeaders, resp);
		}

		void EnqueueHttpRequestAsync(std::string method,
		                             std::string url,
		                             std::string bodyJson,
		                             std::vector<std::pair<std::string, std::string>> headers,
		                             std::function<void(smash4_online::HttpPostResponse)> cb,
		                             uint32_t timeoutMs)
		{
			std::lock_guard lk(g_httpMtx);
			if (g_httpStop)
			{
				if (g_httpWorker.joinable())
					return;
				g_httpStop = false;
				g_httpStoppingFast.store(false, std::memory_order_release);
			}
			if (g_httpQueue.size() >= 32u)
				g_httpQueue.pop_front();
			g_httpQueue.push_back(PendingHttpJob{
				std::move(method), std::move(url), std::move(bodyJson), std::move(headers), std::move(cb), {}, timeoutMs
			});
			if (!g_httpWorker.joinable())
				g_httpWorker = std::thread(&HttpWorkerLoop);
			g_httpCv.notify_one();
		}

		void EnqueueHttpRequestExAsync(std::string method,
		                               std::string url,
		                               std::string bodyJson,
		                               std::vector<std::pair<std::string, std::string>> headers,
		                               std::function<void(HttpRespEx)> cbEx,
		                               uint32_t timeoutMs = 4000u)
		{
			std::lock_guard lk(g_httpMtx);
			if (g_httpStop)
			{
				if (g_httpWorker.joinable())
					return;
				g_httpStop = false;
				g_httpStoppingFast.store(false, std::memory_order_release);
			}
			if (g_httpQueue.size() >= 32u)
				g_httpQueue.pop_front();
			g_httpQueue.push_back(PendingHttpJob{
				std::move(method), std::move(url), std::move(bodyJson), std::move(headers), {}, std::move(cbEx), timeoutMs
			});
			if (!g_httpWorker.joinable())
				g_httpWorker = std::thread(&HttpWorkerLoop);
			g_httpCv.notify_one();
		}

		void StopHttpWorker() noexcept
		{
			std::thread toJoin;
			g_httpStoppingFast.store(true, std::memory_order_release);
			{
				std::lock_guard lk(g_httpMtx);
				g_httpStop = true;
				// Retain up to 2 short-timeout POST jobs (e.g. match-end telemetry / ranked report-leave)
				// capped at 2000 ms so closing Cemu right after or mid-Ranked set flushes cleanly,
				// while discarding any queued background GETs immediately.
				std::deque<PendingHttpJob> flushPosts;
				for (auto& j : g_httpQueue)
				{
					if (j.method == "POST" && j.timeoutMs <= 2500u && flushPosts.size() < 2u)
					{
						j.timeoutMs = std::min<uint32_t>(j.timeoutMs, 2000u);
						flushPosts.push_back(std::move(j));
					}
				}
				g_httpQueue.swap(flushPosts);
				g_httpCv.notify_all();
				if (g_httpWorker.joinable())
					toJoin = std::move(g_httpWorker);
			}
#if defined(_WIN32)
			// Abort any in-flight cancelable background HTTP job (e.g. a 15s ruleset/relay GET)
			// immediately so shutdown never stalls waiting on a hung TCP read.
			{
				std::lock_guard hlk(g_httpHandleMtx);
				if (g_activeHttpAllowCancelOnStop)
				{
					if (g_activeHttpRequest)
					{
						::WinHttpCloseHandle(g_activeHttpRequest);
						g_activeHttpRequest = nullptr;
					}
					if (g_activeHttpConnect)
					{
						::WinHttpCloseHandle(g_activeHttpConnect);
						g_activeHttpConnect = nullptr;
					}
					if (g_activeHttpSession)
					{
						::WinHttpCloseHandle(g_activeHttpSession);
						g_activeHttpSession = nullptr;
					}
				}
			}
#endif
			if (toJoin.joinable())
				toJoin.join();
			std::lock_guard lk(g_httpMtx);
			g_httpStop = false;
			g_httpStoppingFast.store(false, std::memory_order_release);
		}

		smash4_online::OfficialModeRulesetEntry GetOfficialModeRulesetLocked(
			std::string_view gameSlug,
			smash4_online::OfficialPlayMode mode)
		{
			std::string slug(gameSlug);
			for (char& c : slug)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			if (slug.empty())
				slug = "vanilla";
			if (const auto* found = g_officialRulesets.find(slug, mode))
				return *found;
			if (slug == "4xm_182" || slug == "4xm-1.8.2" || slug == "4xm_dev")
			{
				if (const auto* found4xm = g_officialRulesets.find("4xm", mode))
					return *found4xm;
			}
			// Unknown/unlisted mod slugs fall back to canonical Smash 4 ("smash4") rather than
			// masquerading as a dedicated official game entry.
			return smash4_online::default_official_mode_ruleset(
				(slug == "4xm" || slug == "4xm_182" || slug == "4xm-1.8.2" || slug == "4xm_dev") ? "4xm" : "smash4",
				mode);
		}

		void HandleOfficialRulesetsHttpResponse(HttpRespEx respEx)
		{
			if (respEx.base.transport_ok && respEx.base.http_status == 304)
			{
				std::lock_guard lk(g_mtx);
				g_officialRulesetsFetchInFlight = false;
				return;
			}
			if (respEx.base.transport_ok && respEx.base.http_status == 200 && !respEx.base.body.empty())
			{
				smash4_online::OfficialRulesetsBundle parsed{};
				std::string err;
				if (smash4_online::parse_official_rulesets_bundle_json(respEx.base.body, parsed, &err))
				{
					std::lock_guard lk(g_mtx);
					g_officialRulesets = std::move(parsed);
					if (!respEx.etag.empty())
						g_officialRulesetsEtag = respEx.etag;
					else if (!g_officialRulesets.bundle_hash.empty())
						g_officialRulesetsEtag = "\"" + g_officialRulesets.bundle_hash + "\"";
					g_officialRulesetsFetchInFlight = false;
					EmitLog("[ForGlory:Rulesets] Loaded official rulesets rev=" +
						std::to_string(g_officialRulesets.revision) +
						" entries=" + std::to_string(g_officialRulesets.entries.size()));
					return;
				}
				EmitLog("[ForGlory:Rulesets] Parse error on /v1/rulesets/official: " + err);
			}
			std::lock_guard lk(g_mtx);
			g_officialRulesetsFetchInFlight = false;
		}

		bool ParseServerStatusJsonLocked(std::string_view json)
		{
			if (json.empty() || !Hygiene::ValidateJsonNestingDepth(json))
				return false;
			picojson::value v;
			if (!picojson::parse(v, std::string(json)).empty() || !v.is<picojson::object>())
				return false;
			const auto& obj = v.get<picojson::object>();
			auto getStr = [&](const char* key) -> std::string {
				const auto it = obj.find(key);
				if (it != obj.end() && it->second.is<std::string>())
					return TrimAscii(it->second.get<std::string>());
				return {};
			};
			const std::string minVer = getStr("minOnlineVersion");
			const std::string latestVer = getStr("latestVersion");
			bool updated = false;
			uint8_t maj = 0u, min = 0u, pat = 0u;
			if (!minVer.empty() && ParseSemverTriple(minVer, maj, min, pat))
			{
				g_serverMinOnlineVersion = std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(pat);
				updated = true;
			}
			if (!latestVer.empty() && ParseSemverTriple(latestVer, maj, min, pat))
			{
				g_serverLatestVersion = std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(pat);
				updated = true;
			}
			const auto maintIt = obj.find("maintenance");
			if (maintIt != obj.end() && maintIt->second.is<picojson::object>())
			{
				const auto& mObj = maintIt->second.get<picojson::object>();
				auto getMaintStr = [&](const char* key) -> std::string {
					const auto it = mObj.find(key);
					if (it != mObj.end() && it->second.is<std::string>())
						return TrimAscii(it->second.get<std::string>());
					return {};
				};
				const std::string msg = SanitizeMaintenancePopupField(getMaintStr("message"), 200u);
				const std::string eta = SanitizeMaintenancePopupField(getMaintStr("eta"), 64u);
				if (!msg.empty())
				{
					g_serverMaintenanceActive = true;
					g_serverMaintenanceMessage = msg;
					g_serverMaintenanceEta = eta;
					g_mmMaintenanceActive = false;
					g_mmMaintenanceEta.clear();
				}
				else
				{
					g_serverMaintenanceActive = false;
					g_serverMaintenanceMessage.clear();
					g_serverMaintenanceEta.clear();
					g_mmMaintenanceActive = false;
					g_mmMaintenanceEta.clear();
				}
				updated = true;
			}
			else if (maintIt == obj.end() || maintIt->second.is<picojson::null>())
			{
				if (obj.find("ok") != obj.end() || updated)
				{
					g_serverMaintenanceActive = false;
					g_serverMaintenanceMessage.clear();
					g_serverMaintenanceEta.clear();
					g_mmMaintenanceActive = false;
					g_mmMaintenanceEta.clear();
					updated = true;
				}
			}
			return updated;
		}

		void HandleServerStatusHttpResponse(HttpRespEx respEx)
		{
			std::lock_guard lk(g_mtx);
			g_serverStatusFetchInFlight = false;
			g_serverStatusPollClock.fetchedMs = MonotonicNowMs();
			if (respEx.base.transport_ok && respEx.base.http_status == 200 && !respEx.base.body.empty())
			{
				if (ParseServerStatusJsonLocked(respEx.base.body))
				{
					EmitLog("[ForGlory:Update] Server status loaded: minOnline=" + g_serverMinOnlineVersion +
						" latest=" + g_serverLatestVersion +
						" maintenance=" + (g_serverMaintenanceActive ? "active" : "off"));
				}
			}
		}

		bool EnqueueRankedWindowCloseLeaveIfActiveLocked()
		{
			if (!g_initialized || g_rankedMatchId.empty() || g_rankedSetOver || g_rankedAbortReported)
				return false;
			ParseUserJsonFileLocked(false);
			const std::string baseUrl = ResolveRankedApiBaseUrlLocked();
			if (baseUrl.empty())
				return false;
			g_rankedAbortReported = true;
			picojson::object o;
			if (!g_userIdentity.uid_str.empty())
				o["uid"] = picojson::value(g_userIdentity.uid_str);
			if (!g_userIdentity.play_key.empty())
				o["playKey"] = picojson::value(g_userIdentity.play_key);
			o["matchId"] = picojson::value(g_rankedMatchId);
			o["kind"] = picojson::value("left");
			o["beforeStageSelect"] = picojson::value(!g_rankedEnteredStageSelect);
			o["cause"] = picojson::value("window_close");
			const std::string body = picojson::value(o).serialize();
			auto headers = BuildRankedHeadersLocked(/*isPost=*/true);
			EmitLog("[ForGlory:Ranked] Window close during unfinished Ranked set -> POST " +
				baseUrl + "/v1/ranked/report-leave (matchId=" + g_rankedMatchId +
				" beforeStageSelect=" + (!g_rankedEnteredStageSelect ? "1" : "0") + ")");
			EnqueueHttpRequestAsync(
				"POST",
				baseUrl + "/v1/ranked/report-leave",
				body,
				std::move(headers),
				[](smash4_online::HttpPostResponse resp) {
					EmitLog("[ForGlory:Ranked] Window-close report-leave finished (ok=" +
						std::to_string(resp.transport_ok ? 1 : 0) +
						" status=" + std::to_string(resp.http_status) + ")");
				},
				/*timeoutMs=*/1800u);
			return true;
		}

		void MaybeRefreshOfficialRulesetsForRevLocked(uint32_t serverRev)
		{
			if (serverRev == 0u || static_cast<uint64_t>(serverRev) <= g_officialRulesets.revision)
				return;
			if (g_officialRulesetsFetchInFlight)
				return;
			const std::string baseUrl = ResolveRankedApiBaseUrlLocked();
			if (baseUrl.empty())
				return;
			g_officialRulesetsFetchInFlight = true;
			std::vector<std::pair<std::string, std::string>> hdrs;
			hdrs.emplace_back("Accept", "application/json");
			EnqueueHttpRequestExAsync(
				"GET",
				baseUrl + "/v1/rulesets/official",
				{},
				std::move(hdrs),
				&HandleOfficialRulesetsHttpResponse,
				/*timeoutMs=*/4000u);
		}

		smash4_online::ReplayRecorder g_replayRecorder;
		bool g_replayRecording = false;
		std::string g_lastReplayPath;
		uint32_t g_replayFramesRecorded = 0u;
		std::string g_replayMatchId;
		uint32_t g_replayGameNum = 1u;

		// Bounded live spectate uploader state (zero allocation/work when idle).
		smash4_online::SpectateUploader g_spectateUploader;
		bool g_spectateWatching = false;
		bool g_spectateUploadEnabled = false;
		std::string g_spectateStreamId;
		uint32_t g_spectateGameNum = 1u;
		uint8_t g_spectateNumPlayers = 2u;
		uint32_t g_spectateLastChunksEmitted = 0u;
		SpectateChunkSinkFn g_spectateChunkSink;
		std::atomic<uint32_t> g_spectatePendingHttpJobs{ 0u };
		// Strictly 1 WinHTTP spectate chunk in flight at a time (BrawlOnline players-first cap).
		constexpr uint32_t kMaxPendingSpectateHttpJobs = 1u;

		// BrawlOnline-style LEDBAT base-delay / futile-after / quiet-troubles guard
		// wrapping HTTP ingest dispatch so spectate uploads never starve live gameplay UDP.
		struct SpectateHttpLedbatGuard
		{
			static constexpr uint64_t kBucketUs = 60'000'000ull; // 1-minute min-RTT buckets
			static constexpr size_t kNumBuckets = 10u;
			static constexpr float kTargetQueuingDelayMs = smash4_online::kSpectateLedbatTargetDelayMs; // 25 ms
			static constexpr uint64_t kFutileAfterUs = static_cast<uint64_t>(smash4_online::kSpectateFutilePauseMs) * 1000ull; // 4 s
			static constexpr uint64_t kQuietCleanResumeUs = static_cast<uint64_t>(smash4_online::kSpectateCleanResumeMs) * 1000ull; // 5 s
			static constexpr uint64_t kLedbatResumeUs = static_cast<uint64_t>(smash4_online::kSpectateLedbatResumeMs) * 1000ull; // 2 s
			static constexpr uint32_t kMaxRealPauses = smash4_online::kSpectateMaxRealPauses; // 3 strikes

			struct Bucket
			{
				uint64_t id = 0ull;
				float minRttMs = 0.0f;
				bool valid = false;
			};

			std::mutex mtx;
			std::array<Bucket, kNumBuckets> buckets{};
			float lastIngestRttMs = 0.0f;
			float lastPeerRttMs = 0.0f;
			uint32_t lastRollbackDepth = 0u;
			bool paused = false;
			bool pausedForGameplay = false;
			bool handedOff = false;
			uint32_t realPauses = 0u;
			uint32_t excusedPauses = 0u;
			uint64_t pausedSinceUs = 0ull;
			uint64_t cleanSinceUs = 0ull;
			uint32_t httpErrorStreak = 0u;
			uint64_t backoffUntilUs = 0ull;

			void Reset() noexcept
			{
				std::lock_guard lk(mtx);
				buckets = {};
				lastIngestRttMs = 0.0f;
				lastPeerRttMs = 0.0f;
				lastRollbackDepth = 0u;
				paused = false;
				pausedForGameplay = false;
				handedOff = false;
				realPauses = 0u;
				excusedPauses = 0u;
				pausedSinceUs = 0ull;
				cleanSinceUs = 0ull;
				httpErrorStreak = 0u;
				backoffUntilUs = 0ull;
			}

			float BaseDelayMsLocked(uint64_t nowUs) const noexcept
			{
				const uint64_t curBid = nowUs / kBucketUs;
				float best = 0.0f;
				for (const auto& b : buckets)
				{
					if (!b.valid || curBid < b.id || (curBid - b.id) >= kNumBuckets)
						continue;
					if (best == 0.0f || b.minRttMs < best)
						best = b.minRttMs;
				}
				return best;
			}

			void ObserveGameplayLocked(bool gameplayTroubled, bool ledbatHigh, uint64_t nowUs) noexcept
			{
				if (handedOff)
					return;
				const bool troubled = gameplayTroubled || ledbatHigh;
				if (!paused)
				{
					if (troubled)
					{
						paused = true;
						pausedForGameplay = gameplayTroubled;
						pausedSinceUs = nowUs;
						cleanSinceUs = 0ull;
					}
					return;
				}

				if (troubled)
				{
					cleanSinceUs = 0ull;
					// Futile-after guard: if gameplay trouble persists for >= 4s while upload is paused,
					// spectate upload was not the cause -> excuse pause and resume.
					if (pausedForGameplay && nowUs >= pausedSinceUs && (nowUs - pausedSinceUs) >= kFutileAfterUs)
					{
						paused = false;
						pausedForGameplay = false;
						++excusedPauses;
					}
					return;
				}

				// Quiet-troubles clean resume window: require 5s clean gameplay (2s for LEDBAT-only).
				if (cleanSinceUs == 0ull)
					cleanSinceUs = nowUs;
				const uint64_t needUs = pausedForGameplay ? kQuietCleanResumeUs : kLedbatResumeUs;
				if (nowUs >= cleanSinceUs && (nowUs - cleanSinceUs) >= needUs)
				{
					if (pausedForGameplay)
					{
						++realPauses;
						if (realPauses >= kMaxRealPauses)
							handedOff = true;
					}
					paused = false;
					pausedForGameplay = false;
					cleanSinceUs = 0ull;
				}
			}

			void RecordHttpOutcome(bool ok, float rttMs, uint64_t nowUs, smash4_online::SpectateLinkTelemetry& outTel) noexcept
			{
				std::lock_guard lk(mtx);
				bool ledbatHigh = false;
				if (ok && std::isfinite(rttMs) && rttMs > 0.0f)
				{
					httpErrorStreak = 0u;
					backoffUntilUs = 0ull;
					lastIngestRttMs = rttMs;
					const uint64_t bid = nowUs / kBucketUs;
					auto& b = buckets[static_cast<size_t>(bid % kNumBuckets)];
					if (!b.valid || b.id != bid || rttMs < b.minRttMs)
					{
						b.id = bid;
						b.minRttMs = rttMs;
						b.valid = true;
					}
					const float baseMs = BaseDelayMsLocked(nowUs);
					const float qDelayMs = (baseMs > 0.0f && rttMs > baseMs) ? (rttMs - baseMs) : 0.0f;
					ledbatHigh = (qDelayMs > kTargetQueuingDelayMs);
				}
				else if (!ok)
				{
					++httpErrorStreak;
					const uint64_t shift = std::min<uint64_t>(httpErrorStreak - 1u, 3u);
					backoffUntilUs = nowUs + (1'000'000ull << shift); // 1s -> 2s -> 4s -> 8s
					ledbatHigh = true;
				}
				ObserveGameplayLocked(/*gameplayTroubled=*/false, ledbatHigh, nowUs);
				outTel.ingest_rtt_ms = lastIngestRttMs;
				outTel.peer_rtt_ms = lastPeerRttMs;
				outTel.recent_rollback_depth = lastRollbackDepth;
			}

			void ObserveTransportMetrics(float peerRttMs, uint32_t maxRollbackDepth, uint64_t stallMs, uint64_t nowUs,
			                             smash4_online::SpectateLinkTelemetry& outTel) noexcept
			{
				std::lock_guard lk(mtx);
				if (std::isfinite(peerRttMs) && peerRttMs > 0.0f)
					lastPeerRttMs = peerRttMs;
				const uint32_t rbDelta = (maxRollbackDepth > lastRollbackDepth) ? (maxRollbackDepth - lastRollbackDepth) : 0u;
				lastRollbackDepth = maxRollbackDepth;
				const bool gameplayTroubled = (stallMs >= 100u) || (rbDelta >= 2u);
				const float baseMs = BaseDelayMsLocked(nowUs);
				const float qDelayMs = (baseMs > 0.0f && lastIngestRttMs > baseMs) ? (lastIngestRttMs - baseMs) : 0.0f;
				const bool ledbatHigh = (qDelayMs > kTargetQueuingDelayMs);
				ObserveGameplayLocked(gameplayTroubled, ledbatHigh, nowUs);
				outTel.ingest_rtt_ms = lastIngestRttMs;
				outTel.peer_rtt_ms = lastPeerRttMs;
				outTel.recent_rollback_depth = maxRollbackDepth;
				outTel.own_late_pct = (stallMs >= 100u) ? 10.0f : 0.0f;
			}

			bool CanDispatch(uint64_t nowUs) noexcept
			{
				std::lock_guard lk(mtx);
				if (handedOff || paused)
					return false;
				if (backoffUntilUs != 0ull && nowUs < backoffUntilUs)
					return false;
				return true;
			}
		};

		SpectateHttpLedbatGuard g_spectateLedbatGuard;

		uint64_t MonotonicNowUs() noexcept
		{
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		uint32_t ParseSpectateMatchIdNum(std::string_view raw) noexcept
		{
			if (!raw.empty())
			{
				char* endPtr = nullptr;
				const std::string s(raw);
				const unsigned long parsed = std::strtoul(s.c_str(), &endPtr, 10);
				if (endPtr && *endPtr == '\0' && parsed > 0ul)
					return static_cast<uint32_t>(parsed);
			}
			uint32_t h = 2166136261u;
			for (char c : raw)
			{
				h ^= static_cast<uint8_t>(c);
				h *= 16777619u;
			}
			return (h == 0u) ? 1u : h;
		}

		void StartSpectateUploaderLocked(const std::string& matchId,
		                                 uint32_t game,
		                                 bool listed,
		                                 const smash4_online::MatchSetupPacket* setupOpt,
		                                 const std::string& metaJson)
		{
			if (g_spectateUploader.active())
			{
				g_spectateUploader.stop(nullptr, MonotonicNowUs());
				g_spectateLastChunksEmitted =
					static_cast<uint32_t>(std::min<uint64_t>(g_spectateUploader.stats().chunks_emitted, UINT32_MAX));
			}
			g_spectateLedbatGuard.Reset();
			g_spectateStreamId = matchId.empty() ? std::string("smash4") : matchId;
			g_spectateGameNum = std::max<uint32_t>(1u, game);
			g_spectateNumPlayers = setupOpt
				? std::clamp<uint8_t>(static_cast<uint8_t>(setupOpt->players.size()), 2u, 4u)
				: 2u;

			const bool wantUpload = listed &&
				(g_spectateUploadEnabled ||
				 static_cast<bool>(g_spectateChunkSink) ||
				 ParseEnvBool4Glory("SPECTATE_UPLOAD", false));
			if (!wantUpload)
				return;

			smash4_online::MatchSetupPacket setup{};
			if (setupOpt && setupOpt->players.size() >= 2u)
			{
				setup = *setupOpt;
			}
			else
			{
				setup.mode = smash4_online::kMatchModeDirect;
				setup.stage_id = 1u;
				setup.stock_count = 2u;
				setup.time_seconds = 360u;
				setup.ruleset_bits = smash4_online::kRuleSkipResults;
				setup.match_index = g_spectateGameNum;
				setup.set_game_number = static_cast<uint8_t>(
					std::clamp<uint32_t>(g_spectateGameNum, 1u, smash4_online::kMatchSetupMaxSetGameNumber));
				setup.session_seed = 1ull;
				setup.match_seed = smash4_online::derive_match_seed_v1(setup.session_seed, setup.match_index);
				setup.mod_manifest_sha256 = g_activeManifestSha256;
				setup.active_player_mask = static_cast<uint8_t>((1u << g_spectateNumPlayers) - 1u);
				for (uint8_t s = 0u; s < g_spectateNumPlayers; ++s)
				{
					smash4_online::MatchPlayerSetup mp{};
					mp.slot = s;
					mp.pad_type = smash4_online::PadType::kGcc;
					mp.fighter_id = 4u;
					mp.team_id = smash4_online::kMatchTeamNone;
					setup.players.push_back(mp);
				}
			}

			std::vector<uint8_t> s4msBytes;
			if (!smash4_online::encode_match_setup_packet(setup, s4msBytes))
				return;

			smash4_online::SpectateStreamHeader hdr{};
			hdr.match_id = ParseSpectateMatchIdNum(g_spectateStreamId);
			hdr.game_number = g_spectateGameNum;
			hdr.game_uid = smash4_online::compute_spectate_game_uid(
				hdr.match_id, setup.session_seed, hdr.game_number, s4msBytes);
			hdr.sim_version = smash4_online::kSm4RepSimVersion;
			hdr.engine_version = smash4_online::kSm4RepEngineVersion;
			hdr.mod_abi_version = smash4_online::kSm4RepModAbiVersion;
			hdr.boot_epoch_ticks = 0ll;
			hdr.match_setup_bytes = std::move(s4msBytes);
			hdr.meta_json = metaJson;

			smash4_online::SpectateUploaderConfig ucfg{};
			ucfg.initial_role = smash4_online::SpectateRole::kPrimary;
			ucfg.num_players = g_spectateNumPlayers;
			ucfg.chunk_frames = smash4_online::kSpectateDefaultChunkFrames;
			ucfg.enable_xor_rle = true;
			ucfg.max_queue_bytes = smash4_online::kSpectateMaxQueueBytes;
			ucfg.max_unacked_bytes = smash4_online::kSpectateMaxUnackedBytes;
			ucfg.ledbat_target_delay_ms = smash4_online::kSpectateLedbatTargetDelayMs;
			ucfg.futile_pause_ms = smash4_online::kSpectateFutilePauseMs;
			ucfg.clean_resume_ms = smash4_online::kSpectateCleanResumeMs;
			ucfg.ledbat_resume_ms = smash4_online::kSpectateLedbatResumeMs;
			ucfg.max_real_pauses = smash4_online::kSpectateMaxRealPauses;

			const std::string baseUrl = ResolveRankedApiBaseUrlLocked();
			const std::string streamId = g_spectateStreamId;
			const std::string playKey = g_userIdentity.play_key;
			const SpectateChunkSinkFn sinkCopy = g_spectateChunkSink;

			smash4_online::SpectateUploaderCallbacks cbs{};
			cbs.on_chunk = [baseUrl, streamId, playKey, sinkCopy](
				smash4_online::SpectateChunkKind kind,
				uint32_t chunkSeq,
				const std::vector<uint8_t>& chunkBytes) -> bool {
				if (chunkBytes.empty() || chunkBytes.size() > smash4_online::kSpectateMaxChunkBytes)
					return false;
				if (sinkCopy)
				{
					const bool accepted = sinkCopy(kind, chunkSeq, chunkBytes);
					if (accepted)
						g_spectateUploader.ack_bytes(chunkBytes.size());
					return accepted;
				}
				if (baseUrl.empty() || playKey.empty())
					return false;
				const uint64_t sentUs = MonotonicNowUs();
				if (!g_spectateLedbatGuard.CanDispatch(sentUs))
					return false;
				// Atomic CAS enforces strictly <= 1 inflight WinHTTP spectate upload.
				uint32_t expected = 0u;
				if (!g_spectatePendingHttpJobs.compare_exchange_strong(
					expected, kMaxPendingSpectateHttpJobs, std::memory_order_acq_rel, std::memory_order_acquire))
					return false;
				const size_t byteLen = chunkBytes.size();
				std::string url = baseUrl + "/v1/live/" + UrlEncodeQuery(streamId) + "/chunk";
				std::string rawBody(reinterpret_cast<const char*>(chunkBytes.data()), chunkBytes.size());
				std::vector<std::pair<std::string, std::string>> headers = {
					{ "Content-Type", "application/octet-stream" },
					{ "X-Play-Key", playKey },
				};
				EnqueueHttpRequestAsync(
					"POST", std::move(url), std::move(rawBody), std::move(headers),
					[byteLen, sentUs](smash4_online::HttpPostResponse resp) {
						g_spectatePendingHttpJobs.fetch_sub(1u, std::memory_order_acq_rel);
						g_spectateUploader.ack_bytes(byteLen);
						const uint64_t nowUs = MonotonicNowUs();
						const bool ok = (resp.transport_ok && resp.http_status >= 200 && resp.http_status < 300);
						const float rttMs = (nowUs > sentUs)
							? static_cast<float>(nowUs - sentUs) / 1000.0f
							: 1.0f;
						smash4_online::SpectateLinkTelemetry tel{};
						g_spectateLedbatGuard.RecordHttpOutcome(ok, rttMs, nowUs, tel);
						g_spectateUploader.update_telemetry(tel);
					});
				return true;
			};

			g_spectateLastChunksEmitted = 0u;
			(void)g_spectateUploader.start(ucfg, hdr, std::move(cbs), MonotonicNowUs());
		}

		void SpectatePumpOnceLocked(uint64_t nowUs)
		{
			if (!g_spectateUploader.active())
				return;
			const uint64_t effNowUs = (nowUs != 0ull) ? nowUs : MonotonicNowUs();
			if (g_transport.IsConnected())
			{
				const auto hud = g_transport.BuildNetHudMetrics();
				smash4_online::SpectateLinkTelemetry tel{};
				g_spectateLedbatGuard.ObserveTransportMetrics(
					hud.avgPingMs,
					static_cast<uint32_t>(std::min<uint64_t>(hud.maxRollbackDepth, UINT32_MAX)),
					hud.stallMs,
					effNowUs,
					tel);
				g_spectateUploader.update_telemetry(tel);
			}
			g_spectateUploader.pump_once(effNowUs);
			g_spectateLastChunksEmitted =
				static_cast<uint32_t>(std::min<uint64_t>(g_spectateUploader.stats().chunks_emitted, UINT32_MAX));
		}

		void StopSpectateUploaderLocked(uint32_t finalFrame, bool completed)
		{
			if (!g_spectateUploader.active())
				return;
			smash4_online::ReplayEndSummary summary{};
			summary.final_frame = finalFrame;
			summary.end_flags = completed
				? smash4_online::kReplayEndFlagCompleted
				: smash4_online::kReplayEndFlagAborted;
			g_spectateUploader.stop(&summary, MonotonicNowUs());
			g_spectateLastChunksEmitted =
				static_cast<uint32_t>(std::min<uint64_t>(g_spectateUploader.stats().chunks_emitted, UINT32_MAX));
		}

		void RebuildStageStepLocked()
		{
			if (!g_stage.active)
				return;
			const auto& pool = (g_stage.game == 1u) ? g_stage.starters : g_stage.counterpicks;
			if (pool.empty())
			{
				g_stage.decidedStage = 1u;
				return;
			}
			if (g_stage.game == 1u)
			{
				if (g_stage.stepIdx < g_stage.strikePattern.size())
				{
					g_stage.stepRemaining = g_stage.strikePattern[g_stage.stepIdx];
					g_stage.currentActor = (g_stage.stepIdx % 2u == 0u) ? 0 : 1;
				}
				else
				{
					g_stage.stepRemaining = 0u;
				}
			}
			else
			{
				if (g_stage.stepIdx == 0u && g_stage.bans > 0u)
				{
					g_stage.stepRemaining = g_stage.bans;
					g_stage.currentActor = (g_stage.winnerPrev <= 1u) ? static_cast<int>(g_stage.winnerPrev) : 0;
				}
				else
				{
					g_stage.stepRemaining = 1u;
					g_stage.currentActor = (g_stage.winnerPrev <= 1u) ? (1 - static_cast<int>(g_stage.winnerPrev)) : 1;
				}
			}
		}

		void ExpandLinkedStagesLocked(uint8_t stageId, std::vector<uint8_t>& out)
		{
			auto pushUnique = [&](uint8_t sid) {
				if (std::find(out.begin(), out.end(), sid) == out.end())
					out.push_back(sid);
			};
			pushUnique(stageId);
			for (const auto& grp : g_stage.linkedStages)
			{
				if (std::find(grp.begin(), grp.end(), stageId) != grp.end())
				{
					for (uint8_t peer : grp)
						pushUnique(peer);
				}
			}
		}

		void ComputeDsrLockedForSideLocked(int side, std::vector<uint8_t>& out)
		{
			out.clear();
			if (!g_stage.dsr || g_stage.dsrMode == smash4_online::stage_strike::StrikeDsrMode::kNone ||
			    g_stage.game <= 1u || side < 0 || side >= 2)
			{
				return;
			}
			if (g_stage.dsrMode == smash4_online::stage_strike::StrikeDsrMode::kModified)
			{
				const uint8_t lastW = g_stage.lastWonStage[side];
				if (lastW != 0xFFu)
					ExpandLinkedStagesLocked(lastW, out);
			}
			else
			{
				for (uint8_t w : g_stage.wonStages[side])
					ExpandLinkedStagesLocked(w, out);
			}
		}

		BrawlOnlineCore::StageSetupView BuildStageViewLocked()
		{
			BrawlOnlineCore::StageSetupView v{};
			v.active = g_stage.active;
			if (!v.active)
				return v;
			v.game = g_stage.game;
			v.anyonePicks = g_stage.anyonePicks;
			v.alternateStages = g_stage.alternateStages;
			v.freePickAllStages = g_stage.freePickAllStages;
			v.isDoubles = g_stage.isDoubles || g_stage.teamsPlan.valid;
			v.omegaStages = g_stage.omegaStages;
			v.linkedStages = g_stage.linkedStages;
			v.dsrMode = static_cast<uint8_t>(g_stage.dsrMode);
			v.struck = g_stage.struck;
			v.decidedStage = g_stage.decidedStage;
			v.page = (g_stage.game == 1u) ? g_stage.starters : g_stage.counterpicks;
			if (g_stage.game > 1u && !g_stage.freePickAllStages)
			{
				for (uint8_t om : g_stage.omegaStages)
				{
					if (std::find(v.page.begin(), v.page.end(), om) == v.page.end())
						v.page.push_back(om);
				}
			}
			if (g_stage.stepIdx > 0u || g_stage.bans == 0u)
				ComputeDsrLockedForSideLocked(g_stage.currentActor, v.dsrLocked);
			for (uint8_t s : v.page)
			{
				const bool isStruck = std::find(v.struck.begin(), v.struck.end(), s) != v.struck.end();
				const bool isDsr = std::find(v.dsrLocked.begin(), v.dsrLocked.end(), s) != v.dsrLocked.end();
				if (!isStruck && !isDsr)
					v.selectable.push_back(s);
			}
			// Anti-deadlock DSR auto-relax when every remaining non-struck stage is DSR-locked.
			if (v.selectable.empty() && !v.dsrLocked.empty())
			{
				v.dsrLocked.clear();
				for (uint8_t s : v.page)
				{
					if (std::find(v.struck.begin(), v.struck.end(), s) == v.struck.end())
						v.selectable.push_back(s);
				}
			}
			if (v.decidedStage != 0xFFFFu)
			{
				v.type = BrawlOnlineCore::StageStepType::None;
				return v;
			}
			if (g_stage.anyonePicks)
			{
				v.seconds = 0u;
				v.timeUp = false;
			}
			else
			{
				const auto nowSteady = std::chrono::steady_clock::now();
				const int64_t elapsedSec = (g_stage.stepStartSteady.time_since_epoch().count() != 0)
					? std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(nowSteady - g_stage.stepStartSteady).count())
					: 0;
				const int64_t remSec = static_cast<int64_t>(g_stage.stepTimeoutSeconds) - elapsedSec;
				v.seconds = static_cast<uint8_t>(std::clamp<int64_t>(remSec, 0, 255));
				v.timeUp = (remSec <= 0);
			}
			if (g_stage.teamsPlan.valid && g_stage.currentActor >= 0 && g_stage.currentActor < 2)
			{
				const uint8_t activeSide = static_cast<uint8_t>(g_stage.currentActor);
				v.actorSlot = static_cast<int>(g_stage.teamsPlan.CaptainSlotForSide(activeSide));
				v.myTurn = g_stage.anyonePicks || g_stage.teamsPlan.CanSlotActForSide(g_stage.localPort, activeSide);
			}
			else
			{
				v.actorSlot = g_stage.currentActor;
				v.myTurn = g_stage.anyonePicks || (g_stage.currentActor == g_stage.localPort);
			}
			v.count = g_stage.stepRemaining;
			if (g_stage.game == 1u && !g_stage.anyonePicks && !g_stage.strikePattern.empty())
			{
				v.type = BrawlOnlineCore::StageStepType::Strike;
				v.isStriking = true;
			}
			else if (g_stage.game > 1u && g_stage.stepIdx == 0u && g_stage.bans > 0u)
			{
				v.type = BrawlOnlineCore::StageStepType::Ban;
				v.isStriking = true;
			}
			else
			{
				v.type = BrawlOnlineCore::StageStepType::Pick;
				v.isStriking = false;
			}
			return v;
		}

		void StageSetupOnGameResultLocked(uint8_t winnerPort, uint16_t stageId)
		{
			if (!g_stage.active)
				return;
			uint8_t winnerSide = winnerPort;
			if (g_stage.teamsPlan.valid)
			{
				const int side = g_stage.teamsPlan.SideOfSlot(static_cast<int>(winnerPort));
				winnerSide = (side >= 0 && side < 2) ? static_cast<uint8_t>(side) : 0xFEu;
			}
			if (winnerSide < 2u)
			{
				const uint8_t wonSid = static_cast<uint8_t>(stageId & 0xFFu);
				g_stage.wonStages[winnerSide].push_back(wonSid);
				g_stage.lastWonStage[winnerSide] = wonSid;
			}
			g_stage.winnerPrev = winnerSide;
			++g_stage.game;
			g_stage.stepIdx = 0u;
			g_stage.struck.clear();
			g_stage.actions.clear();
			g_stage.decidedStage = 0xFFFFu;
			if (g_stage.bestOf > 0u)
			{
				const size_t need = static_cast<size_t>(g_stage.bestOf / 2u + 1u);
				if (g_stage.wonStages[0].size() >= need || g_stage.wonStages[1].size() >= need)
				{
					g_stage.setDone = true;
					// Immediately mark local Ranked set complete so closing the window while the
					// server report-game response is still PENDING never sends a spurious report-leave.
					if (!g_rankedMatchId.empty())
						g_rankedSetOver = true;
				}
			}
			RebuildStageStepLocked();
			g_stage.stepStartSteady = std::chrono::steady_clock::now();
		}

		void ResetFeatureStateLocked()
		{
			StopSpectateUploaderLocked(g_replayFramesRecorded, false);
			g_spectateWatching = false;
			g_spectateUploadEnabled = false;
			g_spectateStreamId.clear();
			g_spectateGameNum = 1u;
			g_spectateNumPlayers = 2u;
			g_spectateLastChunksEmitted = 0u;
			g_spectateChunkSink = nullptr;
			g_replayRecorder.reset();
			g_replayRecording = false;
			g_stage = {};
			g_rankedSetOver = false;
			g_rankedEndNotice.clear();
			g_rankedMatchId.clear();
			g_rankedLocalSlot = 0;
			g_rankedEnteredStageSelect = false;
			g_rankedAbortReported = false;
			g_rankedRankInfo = {};
			g_rankedLocalBo3.Reset();
			g_officialRulesetsFetchInFlight = false;
		}
	} // namespace Detail

	// ---- Stage Setup ----
	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters,
	                     const std::vector<uint16_t>& counterpicks)
	{
		smash4_online::OfficialModeRulesetEntry official{};
		{
			std::lock_guard lk(Detail::g_mtx);
			official = Detail::GetOfficialModeRulesetLocked(
				Detail::ActiveModRulesetKeyLocked(), smash4_online::OfficialPlayMode::kRanked1v1);
		}
		const auto& r = official.ruleset;
		std::vector<uint16_t> effStarters = starters;
		if (effStarters.empty())
		{
			effStarters.reserve(r.starters.size());
			for (uint8_t s : r.starters)
				effStarters.push_back(s);
		}
		std::vector<uint16_t> effCounterpicks;
		auto pushUniqueCp = [&](uint16_t sid) {
			if (std::find(effCounterpicks.begin(), effCounterpicks.end(), sid) == effCounterpicks.end())
				effCounterpicks.push_back(sid);
		};
		for (uint16_t s : effStarters)
			pushUniqueCp(s);
		if (!counterpicks.empty())
		{
			for (uint16_t cp : counterpicks)
				pushUniqueCp(cp);
		}
		else
		{
			for (uint8_t cp : r.counterpicks)
				pushUniqueCp(cp);
		}
		for (uint8_t om : r.omega_stages)
			pushUniqueCp(om);
		const std::vector<uint8_t> strikes = !r.strikes.empty()
			? r.strikes
			: std::vector<uint8_t>{ 1u, 2u, 1u };
		const bool dsrOn = (r.effective_dsr_mode() != smash4_online::stage_strike::StrikeDsrMode::kNone);
		// Keep alternateStages strictly for dynamic Y-toggle Omega (Rooms / Direct).
		// Explicit Omega counterpick stages in omegaStages (e.g. Vanilla {43,31,49}, 4xM {3,41,10})
		// are allowed directly without enabling dynamic Y-toggle on non-Omega stages.
		const bool altStages = false;
		StageSetupBeginCustom(
			localPort,
			r.best_of > 0u ? r.best_of : 3u,
			effStarters,
			effCounterpicks,
			strikes,
			r.bans,
			dsrOn,
			false,
			altStages);
	}

	void StageSetupBeginCustom(int localPort, uint8_t bestOf,
	                           const std::vector<uint16_t>& starters,
	                           const std::vector<uint16_t>& counterpicks,
	                           const std::vector<uint8_t>& strikes,
	                           uint8_t bans, bool dsr, bool anyonePicks, bool alternateStages,
	                           bool freePickAllStages, bool isDoubles)
	{
		std::lock_guard lk(Detail::g_mtx);
		const auto official = Detail::GetOfficialModeRulesetLocked(
			Detail::ActiveModRulesetKeyLocked(),
			isDoubles ? smash4_online::OfficialPlayMode::kDoubles2v2 : smash4_online::OfficialPlayMode::kRanked1v1);
		const auto& offRuleset = official.ruleset;
		Detail::g_stage = {};
		Detail::g_stage.active = true;
		Detail::g_stage.localPort = std::clamp(localPort, 0, 3);
		Detail::g_stage.bestOf = bestOf;
		Detail::g_stage.bans = bans;
		Detail::g_stage.dsr = dsr;
		Detail::g_stage.dsrMode = !dsr
			? smash4_online::stage_strike::StrikeDsrMode::kNone
			: (Detail::g_room.inRoom
				? smash4_online::stage_strike::StrikeDsrMode::kModified
				: offRuleset.effective_dsr_mode());
		Detail::g_stage.anyonePicks = anyonePicks;
		Detail::g_stage.alternateStages = alternateStages;
		Detail::g_stage.freePickAllStages = freePickAllStages;
		Detail::g_stage.isDoubles = isDoubles;
		Detail::g_stage.omegaStages.clear();
		Detail::g_stage.linkedStages.clear();
		if (Detail::g_room.inRoom)
		{
			const bool unconfiguredRoomDefaults =
				Detail::g_room.ruleset.code.empty() &&
				Detail::g_room.ruleset.starters.empty() &&
				Detail::g_room.ruleset.counterpicks.empty();
			if (unconfiguredRoomDefaults)
			{
				Detail::g_stage.omegaStages = offRuleset.omega_stages;
				for (const auto& grp : offRuleset.linked_stages)
				{
					if (grp.size() >= 2u)
						Detail::g_stage.linkedStages.push_back(grp);
				}
			}
			else
			{
				for (uint16_t s : Detail::g_room.ruleset.omegaStages)
					Detail::g_stage.omegaStages.push_back(static_cast<uint8_t>(s & 0xFFu));
				for (const auto& grp : Detail::g_room.ruleset.linkedStages)
				{
					if (grp.size() >= 2u)
						Detail::g_stage.linkedStages.push_back(grp);
				}
			}
			if (Detail::g_room.teams && !Detail::g_room.slots.empty())
			{
				std::array<Teams2v2SeatInput, 4> seats{};
				size_t activeIdx = 0u;
				for (const auto& sl : Detail::g_room.slots)
				{
					if (!sl.occupied || sl.sittingOut)
						continue;
					if (activeIdx < 4u)
					{
						seats[activeIdx].active = true;
						seats[activeIdx].team = sl.team;
					}
					++activeIdx;
				}
				const auto plan = ResolveTeams2v2StageStrikePlan(seats);
				if (plan.valid)
					Detail::g_stage.teamsPlan = plan;
			}
		}
		else
		{
			Detail::g_stage.omegaStages = offRuleset.omega_stages;
			for (const auto& grp : offRuleset.linked_stages)
			{
				if (grp.size() >= 2u)
					Detail::g_stage.linkedStages.push_back(grp);
			}
		}
		if (!starters.empty())
		{
			Detail::g_stage.starters.clear();
			for (uint16_t s : starters)
				Detail::g_stage.starters.push_back(static_cast<uint8_t>(s & 0xFFu));
		}
		if (!counterpicks.empty())
		{
			Detail::g_stage.counterpicks.clear();
			for (uint16_t s : counterpicks)
			{
				const uint8_t s8 = static_cast<uint8_t>(s & 0xFFu);
				if (std::find(Detail::g_stage.counterpicks.begin(), Detail::g_stage.counterpicks.end(), s8) ==
				    Detail::g_stage.counterpicks.end())
				{
					Detail::g_stage.counterpicks.push_back(s8);
				}
			}
		}
		if (!freePickAllStages)
		{
			for (uint8_t om : Detail::g_stage.omegaStages)
			{
				if (std::find(Detail::g_stage.counterpicks.begin(), Detail::g_stage.counterpicks.end(), om) ==
				    Detail::g_stage.counterpicks.end())
				{
					Detail::g_stage.counterpicks.push_back(om);
				}
			}
		}
		if (anyonePicks)
			Detail::g_stage.strikePattern.clear();
		else
			Detail::g_stage.strikePattern = strikes;
		Detail::RebuildStageStepLocked();
		Detail::g_stage.stepStartSteady = std::chrono::steady_clock::now();
	}

	void StageSetupConfigureTeams2v2(const Teams2v2StageStrikePlan& plan)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_stage.teamsPlan = plan;
	}

	Teams2v2StageStrikePlan StageSetupGetTeams2v2Plan()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.teamsPlan;
	}

	void StageSetupEnd()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_stage = {};
	}

	bool StageSetupIsActive()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.active;
	}

	bool StageSetupSetDone()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.setDone;
	}

	bool StageSetupAct(uint8_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_stage.active || Detail::g_stage.decidedStage != 0xFFFFu)
			return false;
		const auto view = Detail::BuildStageViewLocked();
		if (!view.myTurn)
			return false;
		if (Detail::g_stage.freePickAllStages)
		{
			if (stageId == 0u || stageId == 0xFFu)
				return false;
		}
		else if (std::find(view.selectable.begin(), view.selectable.end(), stageId) == view.selectable.end())
		{
			return false;
		}
		const uint8_t activeSide = (Detail::g_stage.currentActor >= 0 && Detail::g_stage.currentActor < 2)
			? static_cast<uint8_t>(Detail::g_stage.currentActor)
			: 0u;
		const uint8_t recordActorSlot = Detail::g_stage.teamsPlan.valid
			? static_cast<uint8_t>(std::clamp(Detail::g_stage.localPort, 0, 3))
			: activeSide;
		const uint8_t stepBefore = static_cast<uint8_t>(Detail::g_stage.stepIdx & 0xFFu);
		const bool isPickStep = (view.type == BrawlOnlineCore::StageStepType::Pick);
		const bool isBanStep = (view.type == BrawlOnlineCore::StageStepType::Ban);
		Detail::g_stage.actions.push_back({ recordActorSlot, stageId });
		if (isPickStep)
		{
			Detail::g_stage.decidedStage = stageId;
		}
		else
		{
			if (isBanStep)
			{
				std::vector<uint8_t> expanded;
				Detail::ExpandLinkedStagesLocked(stageId, expanded);
				// Anti-deadlock guard (matching RankedStageStrikeState::submit_ban): account for
				// loser DSR during the winner's ban step so a ban (+ linked peers) can never leave
				// 0 DSR-eligible stages for the counterpicker.
				const int loserSide = (Detail::g_stage.winnerPrev <= 1u)
					? (1 - static_cast<int>(Detail::g_stage.winnerPrev))
					: 1;
				std::vector<uint8_t> loserDsr;
				Detail::ComputeDsrLockedForSideLocked(loserSide, loserDsr);
				size_t remainingAfter = 0u;
				for (uint8_t cand : view.selectable)
				{
					if (std::find(expanded.begin(), expanded.end(), cand) != expanded.end())
						continue;
					if (std::find(loserDsr.begin(), loserDsr.end(), cand) != loserDsr.end())
						continue;
					++remainingAfter;
				}
				if (remainingAfter == 0u)
				{
					Detail::g_stage.actions.pop_back();
					return false;
				}
				for (uint8_t sid : expanded)
				{
					if (std::find(view.page.begin(), view.page.end(), sid) != view.page.end() &&
					    std::find(Detail::g_stage.struck.begin(), Detail::g_stage.struck.end(), sid) == Detail::g_stage.struck.end())
					{
						Detail::g_stage.struck.push_back(sid);
					}
				}
			}
			else
			{
				Detail::g_stage.struck.push_back(stageId);
			}
			if (Detail::g_stage.stepRemaining > 0u)
				--Detail::g_stage.stepRemaining;
			if (Detail::g_stage.stepRemaining == 0u)
			{
				++Detail::g_stage.stepIdx;
				Detail::RebuildStageStepLocked();
			}
			const auto after = Detail::BuildStageViewLocked();
			if (after.selectable.size() == 1u && Detail::g_stage.game == 1u)
				Detail::g_stage.decidedStage = after.selectable[0];
			else
				Detail::g_stage.stepStartSteady = std::chrono::steady_clock::now();
		}

		// Broadcast 2v2 Teams captain stage-strike sync packet to all connected peers.
		if (Detail::g_stage.teamsPlan.valid && Detail::g_transport.IsConnected())
		{
			Teams2v2StageSyncPacket pkt{};
			pkt.version = 1u;
			pkt.flags = kTeams2v2SyncFlagIs2v2;
			if (isPickStep)
				pkt.flags |= kTeams2v2SyncFlagIsPick;
			if (isBanStep)
				pkt.flags |= kTeams2v2SyncFlagIsBan;
			if (Detail::g_stage.decidedStage != 0xFFFFu)
				pkt.flags |= kTeams2v2SyncFlagIsDecision;
			pkt.gameNumber = static_cast<uint8_t>(std::min<uint32_t>(Detail::g_stage.game, 255u));
			pkt.stepIndex = stepBefore;
			pkt.actorSlot = recordActorSlot;
			pkt.actorSide = activeSide;
			pkt.stageId = stageId;
			pkt.captainSlots = Detail::g_stage.teamsPlan.captainSlot;
			pkt.teamMasks = {
				Detail::g_stage.teamsPlan.TeamMaskForSide(0u),
				Detail::g_stage.teamsPlan.TeamMaskForSide(1u),
			};
			pkt.actionSequence = ++Detail::g_stage.syncSeq;
			std::array<uint8_t, kTeams2v2StageSyncPacketBytes> wire{};
			if (EncodeTeams2v2StageSyncPacket(pkt, wire))
			{
				const uint8_t kind = isPickStep
					? static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStagePick)
					: (isBanStep
						? static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStageBan)
						: static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStageStrike));
				(void)Detail::g_transport.SendSetupAction(kind, 0xFFu, wire, Detail::g_stage.game);
			}
		}
		return true;
	}

	bool StageSetupSyncRemoteAction(int actorSlot, uint8_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_stage.active || Detail::g_stage.decidedStage != 0xFFFFu)
			return false;
		if (!Detail::g_stage.anyonePicks)
		{
			if (Detail::g_stage.teamsPlan.valid)
			{
				const uint8_t activeSide = (Detail::g_stage.currentActor >= 0 && Detail::g_stage.currentActor < 2)
					? static_cast<uint8_t>(Detail::g_stage.currentActor)
					: 0xFFu;
				if (!Detail::g_stage.teamsPlan.CanSlotActForSide(actorSlot, activeSide))
					return false;
			}
			else if (actorSlot != Detail::g_stage.currentActor)
			{
				return false;
			}
		}
		const auto view = Detail::BuildStageViewLocked();
		if (Detail::g_stage.freePickAllStages)
		{
			if (stageId == 0u || stageId == 0xFFu)
				return false;
		}
		else if (std::find(view.selectable.begin(), view.selectable.end(), stageId) == view.selectable.end())
		{
			return false;
		}
		Detail::g_stage.actions.push_back({ static_cast<uint8_t>(actorSlot), stageId });
		if (view.type == BrawlOnlineCore::StageStepType::Pick)
		{
			Detail::g_stage.decidedStage = stageId;
			return true;
		}
		if (view.type == BrawlOnlineCore::StageStepType::Ban)
		{
			std::vector<uint8_t> expanded;
			Detail::ExpandLinkedStagesLocked(stageId, expanded);
			const int loserSide = (Detail::g_stage.winnerPrev <= 1u)
				? (1 - static_cast<int>(Detail::g_stage.winnerPrev))
				: 1;
			std::vector<uint8_t> loserDsr;
			Detail::ComputeDsrLockedForSideLocked(loserSide, loserDsr);
			size_t remainingAfter = 0u;
			for (uint8_t cand : view.selectable)
			{
				if (std::find(expanded.begin(), expanded.end(), cand) != expanded.end())
					continue;
				if (std::find(loserDsr.begin(), loserDsr.end(), cand) != loserDsr.end())
					continue;
				++remainingAfter;
			}
			if (remainingAfter == 0u)
			{
				Detail::g_stage.actions.pop_back();
				return false;
			}
			for (uint8_t sid : expanded)
			{
				if (std::find(view.page.begin(), view.page.end(), sid) != view.page.end() &&
				    std::find(Detail::g_stage.struck.begin(), Detail::g_stage.struck.end(), sid) == Detail::g_stage.struck.end())
				{
					Detail::g_stage.struck.push_back(sid);
				}
			}
		}
		else
		{
			Detail::g_stage.struck.push_back(stageId);
		}
		if (Detail::g_stage.stepRemaining > 0u)
			--Detail::g_stage.stepRemaining;
		if (Detail::g_stage.stepRemaining == 0u)
		{
			++Detail::g_stage.stepIdx;
			Detail::RebuildStageStepLocked();
		}
		const auto after = Detail::BuildStageViewLocked();
		if (after.selectable.size() == 1u && Detail::g_stage.game == 1u)
			Detail::g_stage.decidedStage = after.selectable[0];
		else
			Detail::g_stage.stepStartSteady = std::chrono::steady_clock::now();
		return true;
	}

	bool StageSetupForceDecided(uint8_t actorSlot, uint8_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_stage.active || stageId == 0u || stageId == 0xFFu)
			return false;
		Detail::g_stage.decidedStage = stageId;
		Detail::g_stage.actions.push_back({ actorSlot, stageId });
		return true;
	}

	bool StageSetupApplySyncPacket(const Teams2v2StageSyncPacket& pkt)
	{
		if ((pkt.flags & kTeams2v2SyncFlagIs2v2) == 0u || pkt.stageId > 0xFFu)
			return false;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::g_stage.active || Detail::g_stage.decidedStage != 0xFFFFu)
				return false;
			if (pkt.gameNumber != static_cast<uint8_t>(std::min<uint32_t>(Detail::g_stage.game, 255u)))
				return false;
			if (Detail::g_stage.teamsPlan.valid)
			{
				if (pkt.captainSlots != Detail::g_stage.teamsPlan.captainSlot)
					return false;
				const int slotSide = Detail::g_stage.teamsPlan.SideOfSlot(static_cast<int>(pkt.actorSlot));
				if (slotSide < 0 || static_cast<uint8_t>(slotSide) != pkt.actorSide)
					return false;
			}
		}
		return StageSetupSyncRemoteAction(static_cast<int>(pkt.actorSlot), static_cast<uint8_t>(pkt.stageId & 0xFFu));
	}

	std::vector<uint8_t> StageSetupGetStruckStages()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.struck;
	}

	std::vector<BrawlOnlineCore::StageSetupAction> StageSetupGetActions()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_stage.actions;
	}

	void StageSetupOnGameResult(uint8_t winnerPort, uint16_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::StageSetupOnGameResultLocked(winnerPort, stageId);
	}

	void StageSetupOnGameNotCounted()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_stage.decidedStage = 0xFFFFu;
		Detail::g_stage.stepStartSteady = std::chrono::steady_clock::now();
	}

	void StageSetupOnGameDesyncRestart(uint16_t stageId, uint8_t stageForm)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_stage.active = true;
		Detail::g_stage.decidedStage = stageId;
		(void)stageForm;
	}

	void StageSetupRefreshStepTimer()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_stage.active || Detail::g_stage.decidedStage != 0xFFFFu)
			return;
		if (Detail::g_stage.actions.empty())
			Detail::g_stage.stepStartSteady = std::chrono::steady_clock::now();
	}

	BrawlOnlineCore::StageSetupView StageSetupCurrent()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::BuildStageViewLocked();
	}

	// ---- Ranked ----
	void RankedOnSessionStart(const BrawlOnlineCore::MatchHandover& handover)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_rankedMatchId = ResolveCanonicalRankedMatchId(
			handover.matchId,
			Detail::g_hasStoredAssignment,
			Detail::g_storedAssignment.match_id,
			Detail::g_storedAssignment.canonical_match_id);
		Detail::g_rankedLocalSlot = std::clamp(handover.localSlot, 0, 7);
		Detail::g_rankedEnteredStageSelect = false;
		Detail::g_rankedAbortReported = false;
		Detail::g_rankedSetOver = false;
		Detail::g_rankedEndNotice.clear();
		Detail::g_rankedLocalBo3.Reset();
	}

	void RankedOnStageSelect()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_rankedEnteredStageSelect = true;
	}

	void RankedOnGameResult(const BrawlOnlineCore::ReportedGameResult& res)
	{
		std::string baseUrl;
		std::string matchId;
		std::string uid;
		std::string playKey;
		int localSlot = 0;
		std::vector<std::pair<std::string, std::string>> postHeaders;
		std::vector<std::pair<std::string, std::string>> getHeaders;
		bool locallyDecidedNow = false;
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::ParseUserJsonFileLocked(false);
			baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			matchId = Detail::g_rankedMatchId;
			uid = Detail::g_userIdentity.uid_str;
			playKey = Detail::g_userIdentity.play_key;
			localSlot = Detail::g_rankedLocalSlot;
			postHeaders = Detail::BuildRankedHeadersLocked(true);
			getHeaders = Detail::BuildRankedHeadersLocked(false);
			const bool isTeamReport = (res.numPlayers > 2u);
			uint8_t bo3WinnerSide = 0xFFu;
			if (res.end == 0u)
			{
				if (isTeamReport && res.winner < 4u && (res.presentMask & static_cast<uint8_t>(1u << res.winner)) != 0u)
				{
					uint8_t side0Team = 0u;
					for (int s = 0; s < 4; ++s)
					{
						if ((res.presentMask & static_cast<uint8_t>(1u << s)) != 0u)
						{
							side0Team = res.team[static_cast<size_t>(s)];
							break;
						}
					}
					bo3WinnerSide = (res.team[res.winner] != side0Team) ? 1u : 0u;
				}
				else if (res.winner < 2u)
				{
					bo3WinnerSide = res.winner;
				}
			}
			if (res.end == 0u && bo3WinnerSide < 2u && !matchId.empty())
			{
				if (Detail::g_rankedLocalBo3.RecordNormalWinAndCheckDecided(std::max<uint32_t>(1u, res.game), bo3WinnerSide))
				{
					Detail::g_rankedSetOver = true;
					locallyDecidedNow = true;
				}
			}
			else if ((res.end == 3u || (res.end == 1u && res.quitter == static_cast<uint8_t>(localSlot))) && !matchId.empty())
			{
				Detail::g_rankedAbortReported = true;
			}
		}
		if (locallyDecidedNow)
		{
			Detail::EmitLog("[ForGlory:Ranked] Local Bo3 set decided on game " +
				std::to_string(std::max<uint32_t>(1u, res.game)) +
				" (matchId=" + matchId + ") -> g_rankedSetOver=true");
		}
		if (baseUrl.empty() || matchId.empty())
		{
			Detail::EmitLog("[ForGlory:Ranked] RankedOnGameResult skipped (baseUrlEmpty=" +
				std::to_string(baseUrl.empty() ? 1 : 0) + " matchIdEmpty=" +
				std::to_string(matchId.empty() ? 1 : 0) + " end=" + std::to_string(res.end) + ")");
			return;
		}

		// Desync (end==3) or local quit (end==1 && quitter==localSlot) -> report-leave.
		if (res.end == 3u || (res.end == 1u && res.quitter == static_cast<uint8_t>(localSlot)))
		{
			picojson::object o;
			if (!uid.empty()) o["uid"] = picojson::value(uid);
			if (!playKey.empty()) o["playKey"] = picojson::value(playKey);
			o["matchId"] = picojson::value(matchId);
			o["kind"] = picojson::value(res.end == 3u ? "desync" : "left");
			o["beforeStageSelect"] = picojson::value(false);
			if (res.end == 1u)
				o["early"] = picojson::value(res.frames < 1800u);
			o["cause"] = picojson::value(res.end == 3u ? "in_game_desync" : "local_quit");
			Detail::EmitLog("[ForGlory:Ranked] POST " + baseUrl + "/v1/ranked/report-leave (matchId=" + matchId +
				" kind=" + std::string(res.end == 3u ? "desync" : "left") + ")");
			Detail::EnqueueHttpRequestAsync(
				"POST", baseUrl + "/v1/ranked/report-leave", picojson::value(o).serialize(), std::move(postHeaders),
				[baseUrl, matchId, uid, playKey, getHeaders](smash4_online::HttpPostResponse resp) {
					Detail::HandleRankedReportResponse(baseUrl, matchId, uid, playKey, getHeaders, resp);
				});
			return;
		}

		picojson::object o;
		if (!uid.empty()) o["uid"] = picojson::value(uid);
		if (!playKey.empty()) o["playKey"] = picojson::value(playKey);
		o["matchId"] = picojson::value(matchId);
		o["gameIndex"] = picojson::value(static_cast<double>(std::max<uint32_t>(1u, res.game)));
		const bool isTeamReport = (res.numPlayers > 2u);
		const bool localWon = isTeamReport
			? (res.winner < 4u && localSlot >= 0 && localSlot < 4 &&
			   (res.presentMask & static_cast<uint8_t>(1u << localSlot)) != 0u &&
			   (res.presentMask & static_cast<uint8_t>(1u << res.winner)) != 0u &&
			   res.team[res.winner] == res.team[static_cast<size_t>(localSlot)])
			: (res.winner == static_cast<uint8_t>(localSlot));
		const bool opponentWon = isTeamReport
			? (!localWon && res.winner < 4u && (res.presentMask & static_cast<uint8_t>(1u << res.winner)) != 0u)
			: (res.winner < 2u && !localWon);
		if (localWon)
		{
			if (!uid.empty())
				o["winner"] = picojson::value(uid);
			o["winnerIsOpponent"] = picojson::value(false);
		}
		else if (opponentWon)
		{
			o["winnerIsOpponent"] = picojson::value(true);
		}
		o["stageId"] = picojson::value(static_cast<double>(res.stageId));
		picojson::array chars;
		for (int s = 0; s < 4; ++s)
		{
			if ((res.presentMask & static_cast<uint8_t>(1u << s)) != 0u)
				chars.emplace_back(static_cast<double>(res.fighterId[static_cast<size_t>(s)]));
		}
		if (!chars.empty())
			o["characters"] = picojson::value(std::move(chars));

		Detail::EmitLog("[ForGlory:Ranked] POST " + baseUrl + "/v1/ranked/report-game (matchId=" + matchId +
			" game=" + std::to_string(std::max<uint32_t>(1u, res.game)) +
			" winner=" + std::to_string(res.winner) + ")");
		Detail::EnqueueHttpRequestAsync(
			"POST", baseUrl + "/v1/ranked/report-game", picojson::value(o).serialize(), std::move(postHeaders),
			[baseUrl, matchId, uid, playKey, getHeaders](smash4_online::HttpPostResponse resp) {
				Detail::HandleRankedReportResponse(baseUrl, matchId, uid, playKey, getHeaders, resp);
			});
	}

	void RankedOnPeerGone(bool early)
	{
		std::string baseUrl;
		std::string matchId;
		std::string uid;
		std::string playKey;
		bool beforeSss = true;
		std::vector<std::pair<std::string, std::string>> postHeaders;
		std::vector<std::pair<std::string, std::string>> getHeaders;
		bool alreadyHandled = false;
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::ParseUserJsonFileLocked(false);
			baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			matchId = Detail::g_rankedMatchId;
			uid = Detail::g_userIdentity.uid_str;
			playKey = Detail::g_userIdentity.play_key;
			beforeSss = !Detail::g_rankedEnteredStageSelect;
			alreadyHandled = Detail::g_rankedSetOver || Detail::g_rankedAbortReported;
			if (!alreadyHandled && !matchId.empty())
			{
				Detail::g_rankedSetOver = true;
				Detail::g_rankedAbortReported = true;
			}
			postHeaders = Detail::BuildRankedHeadersLocked(true);
			getHeaders = Detail::BuildRankedHeadersLocked(false);
		}
		if (alreadyHandled)
		{
			Detail::EmitLog("[ForGlory:Ranked] RankedOnPeerGone skipped (set already decided/reported, matchId=" + matchId + ")");
			return;
		}
		if (baseUrl.empty() || matchId.empty())
		{
			Detail::EmitLog("[ForGlory:Ranked] RankedOnPeerGone skipped (baseUrlEmpty=" +
				std::to_string(baseUrl.empty() ? 1 : 0) + " matchIdEmpty=" +
				std::to_string(matchId.empty() ? 1 : 0) + ")");
			return;
		}
		picojson::object o;
		if (!uid.empty()) o["uid"] = picojson::value(uid);
		if (!playKey.empty()) o["playKey"] = picojson::value(playKey);
		o["matchId"] = picojson::value(matchId);
		o["kind"] = picojson::value("opponent_left");
		o["beforeStageSelect"] = picojson::value(beforeSss);
		o["early"] = picojson::value(early);
		o["cause"] = picojson::value(early ? "peer_disconnect_early" : "peer_disconnect");
		Detail::EmitLog("[ForGlory:Ranked] POST " + baseUrl + "/v1/ranked/report-leave (matchId=" + matchId +
			" kind=opponent_left early=" + std::to_string(early ? 1 : 0) + ")");
		Detail::EnqueueHttpRequestAsync(
			"POST", baseUrl + "/v1/ranked/report-leave", picojson::value(o).serialize(), std::move(postHeaders),
			[baseUrl, matchId, uid, playKey, getHeaders](smash4_online::HttpPostResponse resp) {
				Detail::HandleRankedReportResponse(baseUrl, matchId, uid, playKey, getHeaders, resp);
			});
	}

	void RankedOnMatchAbort(bool isDesyncAbort, bool isPeerDiscAbort, bool isLocalLrasAbort,
	                        bool replayStage, uint32_t gameNumber, uint16_t stageId,
	                        uint32_t simFrames, uint32_t desyncRecoveryCount, uint8_t localSlot)
	{
		if (isDesyncAbort)
		{
			if (replayStage)
			{
				StageSetupOnGameDesyncRestart(stageId);
				return;
			}
			BrawlOnlineCore::ReportedGameResult rep{};
			rep.end = 3u;
			rep.game = std::max<uint32_t>(1u, gameNumber);
			rep.stageId = stageId;
			rep.frames = simFrames;
			rep.cancelled = true;
			ForGloryOnline::CoreBackend::RankedOnGameResult(rep);
			return;
		}
		if (!isPeerDiscAbort && !isLocalLrasAbort)
			return;
		if (isPeerDiscAbort)
		{
			{
				std::lock_guard lk(Detail::g_mtx);
				if (Detail::g_rankedSetOver || Detail::g_rankedAbortReported)
					return;
				Detail::g_rankedEnteredStageSelect = true;
			}
			ForGloryOnline::CoreBackend::RankedOnPeerGone(simFrames < 1800u);
			return;
		}
		{
			std::lock_guard lk(Detail::g_mtx);
			if (Detail::g_rankedSetOver || Detail::g_rankedAbortReported)
				return;
			Detail::g_rankedSetOver = true;
			Detail::g_rankedAbortReported = true;
			Detail::g_rankedEnteredStageSelect = true;
		}
		BrawlOnlineCore::ReportedGameResult rep{};
		rep.end = 1u;
		rep.quitter = localSlot;
		rep.game = std::max<uint32_t>(1u, gameNumber);
		rep.stageId = stageId;
		rep.frames = simFrames;
		ForGloryOnline::CoreBackend::RankedOnGameResult(rep);
	}

	void RankedOnPingDeclined()
	{
		std::string baseUrl;
		std::string matchId;
		std::string uid;
		std::string playKey;
		std::vector<std::pair<std::string, std::string>> postHeaders;
		std::vector<std::pair<std::string, std::string>> getHeaders;
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::ParseUserJsonFileLocked(false);
			baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			matchId = Detail::g_rankedMatchId;
			uid = Detail::g_userIdentity.uid_str;
			playKey = Detail::g_userIdentity.play_key;
			postHeaders = Detail::BuildRankedHeadersLocked(true);
			getHeaders = Detail::BuildRankedHeadersLocked(false);
			// High-ping decline cleanly cancels before match start; never allow window-close
			// shutdown to emit a penalized kind="left" report-leave afterwards.
			if (!matchId.empty())
			{
				Detail::g_rankedAbortReported = true;
				Detail::g_rankedSetOver = true;
			}
		}
		if (baseUrl.empty() || matchId.empty())
			return;
		picojson::object o;
		if (!uid.empty()) o["uid"] = picojson::value(uid);
		if (!playKey.empty()) o["playKey"] = picojson::value(playKey);
		o["matchId"] = picojson::value(matchId);
		o["kind"] = picojson::value("ping_declined");
		o["beforeStageSelect"] = picojson::value(true);
		o["cause"] = picojson::value("ping_declined");
		Detail::EnqueueHttpRequestAsync(
			"POST", baseUrl + "/v1/ranked/report-leave", picojson::value(o).serialize(), std::move(postHeaders),
			[baseUrl, matchId, uid, playKey, getHeaders](smash4_online::HttpPostResponse resp) {
				Detail::HandleRankedReportResponse(baseUrl, matchId, uid, playKey, getHeaders, resp);
			});
	}

	void RankedOnSearch()
	{
		std::string baseUrl;
		std::string matchId;
		std::string uid;
		std::string playKey;
		std::vector<std::pair<std::string, std::string>> getHeaders;
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::ParseUserJsonFileLocked(false);
			baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			matchId = Detail::g_rankedMatchId;
			uid = Detail::g_userIdentity.uid_str;
			playKey = Detail::g_userIdentity.play_key;
			getHeaders = Detail::BuildRankedHeadersLocked(false);
			if (!matchId.empty() && !uid.empty() && Detail::g_rankedRankInfo.state == 0u)
				Detail::g_rankedRankInfo.state = 1u;
		}
		if (!baseUrl.empty() && !matchId.empty() && !uid.empty())
			Detail::ScheduleRankedResultFetch(baseUrl, matchId, uid, playKey, std::move(getHeaders));
	}

	void RankedOnCleanup()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_rankedSetOver = false;
		Detail::g_rankedEndNotice.clear();
		Detail::g_rankedMatchId.clear();
		Detail::g_rankedEnteredStageSelect = false;
		Detail::g_rankedAbortReported = false;
	}

	bool RankedIsSetOver()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_rankedSetOver;
	}

	std::string RankedTakeEndNotice()
	{
		std::lock_guard lk(Detail::g_mtx);
		std::string s = std::move(Detail::g_rankedEndNotice);
		Detail::g_rankedEndNotice.clear();
		return s;
	}

	BrawlOnlineCore::RankedRankInfo GetRankedRankInfo()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_rankedRankInfo;
	}

	// ---- Chat & QuickChat ----
	void SetLocalChatDisabled(bool disabled) noexcept
	{
		Detail::g_localChatDisabled.store(disabled, std::memory_order_release);
		if (disabled)
			ForGloryOnline::GlobalChatClient().Shutdown();
	}

	bool IsLocalChatDisabled() noexcept
	{
		return Detail::g_localChatDisabled.load(std::memory_order_acquire);
	}

	namespace Detail
	{
		void OnPeerChatDisabledSignalLocked(int slot, const std::string& peerName, bool disabled)
		{
			if (slot < 0 || slot >= 4)
				return;
			g_peerChatDisabledSlot[static_cast<size_t>(slot)] = disabled;
			if (disabled)
				g_peerChatDisabledName[static_cast<size_t>(slot)] = peerName;
			else
				g_peerChatDisabledName[static_cast<size_t>(slot)].clear();
		}
	} // namespace Detail

	void OnPeerChatDisabledSignal(int slot, const std::string& peerName, bool disabled)
	{
		if (slot < 0 || slot >= 4)
			return;
		std::lock_guard lk(Detail::g_mtx);
		Detail::OnPeerChatDisabledSignalLocked(slot, peerName, disabled);
	}

	void ResetPeerChatDisabledState() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_peerChatDisabledSlot.fill(false);
		Detail::g_peerChatDisabledName.fill({});
	}

	bool IsPeerChatDisabled(int slot) noexcept
	{
		if (slot < 0 || slot >= 4)
			return false;
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_peerChatDisabledSlot[static_cast<size_t>(slot)];
	}

	std::string FormatPeerChatDisabledNotice(std::string_view opponentName, bool rankedBlindActive)
	{
		std::string clean;
		if (!rankedBlindActive)
		{
			clean.reserve(std::min<size_t>(opponentName.size(), 32u));
			for (char ch : opponentName)
			{
				const unsigned char u = static_cast<unsigned char>(ch);
				if (u < 0x20u || u == 0x7Fu)
					continue;
				clean.push_back(ch);
				if (clean.size() >= 32u)
					break;
			}
			while (!clean.empty() && clean.front() == ' ')
				clean.erase(clean.begin());
			while (!clean.empty() && clean.back() == ' ')
				clean.pop_back();
		}
		if (clean.empty())
			clean = "Opponent";
		return clean + " has chat disabled";
	}

	bool ChatSend(const std::string& text)
	{
		if (text.empty())
			return false;

		auto& chat = ForGloryOnline::GlobalChatClient();
		if (chat.HasActiveGroup())
		{
			const auto res = chat.Send(text);
			if (res == ForGloryOnline::ChatClient::SendResult::Sent)
			{
				// Append grey "<Opponent> has chat disabled" notice if any connected peer signaled chat disabled.
				std::vector<std::string> notices;
				{
					std::lock_guard lk(Detail::g_mtx);
					for (size_t i = 0; i < Detail::g_peerChatDisabledSlot.size(); ++i)
					{
						if (!Detail::g_peerChatDisabledSlot[i])
							continue;
						std::string oppName = Detail::g_peerChatDisabledName[i];
						if (oppName.empty() && Detail::g_room.inRoom && i < Detail::g_room.slots.size() &&
						    Detail::g_room.slots[i].occupied)
						{
							oppName = Detail::g_room.slots[i].name;
						}
						notices.push_back(FormatPeerChatDisabledNotice(oppName, /*rankedBlindActive=*/false));
					}
				}
				for (const auto& n : notices)
					chat.AddNotice(n);
				return true;
			}
			if (res == ForGloryOnline::ChatClient::SendResult::NoReaders)
				chat.AddNotice("Nobody can read chat yet.");
			else if (res == ForGloryOnline::ChatClient::SendResult::TooFast)
				chat.AddNotice("You're sending messages too fast.");
			return false;
		}

		std::lock_guard lk(Detail::g_mtx);
		BrawlOnlineCore::ChatMessageView m{};
		m.id = Detail::g_nextChatMsgId++;
		m.kind = 1u;
		m.uid = Detail::g_userIdentity.uid_str;
		m.sender = Detail::g_userIdentity.effective_player_tag();
		m.text = text;
		m.color = (Detail::g_room.inRoom && Detail::g_room.localSlot >= 0) ? Detail::g_room.localSlot : 0;
		Detail::g_chatLines.push_back(std::move(m));

		// If a connected peer has chat disabled, still record/send the sender's message and append
		// a grey system notice ("<OpponentName> has chat disabled") in the sender's chat modal.
		for (size_t i = 0; i < Detail::g_peerChatDisabledSlot.size(); ++i)
		{
			if (!Detail::g_peerChatDisabledSlot[i])
				continue;
			std::string oppName = Detail::g_peerChatDisabledName[i];
			if (oppName.empty() && Detail::g_room.inRoom && i < Detail::g_room.slots.size() &&
			    Detail::g_room.slots[i].occupied)
			{
				oppName = Detail::g_room.slots[i].name;
			}
			BrawlOnlineCore::ChatMessageView sys{};
			sys.id = Detail::g_nextChatMsgId++;
			sys.kind = 2u; // Grey system notice (kSystemColor)
			sys.text = FormatPeerChatDisabledNotice(oppName, /*rankedBlindActive=*/false);
			Detail::g_chatLines.push_back(std::move(sys));
		}

		while (Detail::g_chatLines.size() > 100u)
			Detail::g_chatLines.erase(Detail::g_chatLines.begin());
		Detail::g_chatLastMessageMs = Detail::MonotonicNowMs();
		++Detail::g_chatSerial;
		return true;
	}

	bool ChatInjectPeerMessage(const std::string& sender, const std::string& code, const std::string& text, int color)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (text.empty())
			return false;
		BrawlOnlineCore::ChatMessageView m{};
		m.id = Detail::g_nextChatMsgId++;
		m.kind = 0u;
		m.uid = !code.empty() ? code : sender;
		m.sender = sender.empty() ? "Opponent" : sender;
		m.text = text;
		m.color = std::max(0, color);
		Detail::g_chatLines.push_back(std::move(m));
		if (Detail::g_chatLines.size() > 100u)
			Detail::g_chatLines.erase(Detail::g_chatLines.begin());
		Detail::g_chatLastMessageMs = Detail::MonotonicNowMs();
		++Detail::g_chatSerial;
		return true;
	}

	BrawlOnlineCore::ChatViewSnapshot ChatGetView(uint64_t knownSerial, bool& changedOut)
	{
		auto& chat = ForGloryOnline::GlobalChatClient();
		if (chat.HasActiveGroup())
			return chat.GetView(knownSerial, changedOut);

		std::lock_guard lk(Detail::g_mtx);
		changedOut = (Detail::g_chatSerial != knownSerial);
		BrawlOnlineCore::ChatViewSnapshot snap{};
		snap.active = Detail::g_room.inRoom || Detail::g_hasStoredHandoverPlan || !Detail::g_chatLines.empty();
		snap.isRoom = Detail::g_room.inRoom;
		snap.serial = Detail::g_chatSerial;
		snap.lastMessageMs = Detail::g_chatLastMessageMs;
		snap.code = Detail::g_room.inRoom ? Detail::g_room.code : std::string{};
		snap.title = Detail::g_room.inRoom ? ("Room " + Detail::g_room.code) : "4Glory Chat";
		if (Detail::g_room.inRoom)
		{
			for (size_t i = 0; i < Detail::g_room.slots.size(); ++i)
			{
				const auto& sl = Detail::g_room.slots[i];
				if (!sl.occupied)
					continue;
				BrawlOnlineCore::ChatMemberView cm{};
				cm.uid = !sl.code.empty() ? sl.code : ("slot" + std::to_string(i));
				cm.name = sl.name.empty() ? ("Player " + std::to_string(i + 1)) : sl.name;
				cm.code = sl.code;
				cm.isMe = (static_cast<int>(i) == Detail::g_room.localSlot);
				cm.color = static_cast<int>(i);
				snap.members.push_back(std::move(cm));
			}
		}
		else if (Detail::g_hasStoredHandoverPlan)
		{
			for (const auto& p : Detail::g_storedHandoverPlan.peers)
			{
				BrawlOnlineCore::ChatMemberView cm{};
				cm.uid = !p.connect_code.empty() ? p.connect_code : ("slot" + std::to_string(p.slot));
				cm.name = p.display_name.empty() ? ("Player " + std::to_string(p.slot + 1u)) : p.display_name;
				cm.code = p.connect_code;
				cm.isMe = p.is_local;
				cm.color = static_cast<int>(p.slot);
				if (!p.is_local && snap.code.empty() && !p.connect_code.empty())
					snap.code = p.connect_code;
				snap.members.push_back(std::move(cm));
			}
		}
		snap.recentLines = Detail::g_chatLines;
		return snap;
	}

	void ChatAddNotice(const std::string& text)
	{
		if (text.empty())
			return;
		auto& chat = ForGloryOnline::GlobalChatClient();
		if (chat.HasActiveGroup())
		{
			chat.AddNotice(text);
			return;
		}
		std::lock_guard lk(Detail::g_mtx);
		BrawlOnlineCore::ChatMessageView m{};
		m.id = Detail::g_nextChatMsgId++;
		m.kind = 2u;
		m.text = text;
		Detail::g_chatLines.push_back(std::move(m));
		if (Detail::g_chatLines.size() > 100u)
			Detail::g_chatLines.erase(Detail::g_chatLines.begin());
		Detail::g_chatLastMessageMs = Detail::MonotonicNowMs();
		++Detail::g_chatSerial;
	}

	void ChatLeaveMatchGroup()
	{
		ForGloryOnline::GlobalChatClient().LeaveMatchGroup();
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_peerChatDisabledSlot.fill(false);
		Detail::g_peerChatDisabledName.fill({});
		Detail::g_chatLines.clear();
		Detail::g_chatLastMessageMs = 0u;
		++Detail::g_chatSerial;
	}

	bool ChatReport(const std::string& uid, const std::string& reason)
	{
		return ForGloryOnline::GlobalChatClient().Report(uid, reason);
	}

	void ChatSetHidden(const std::string& uid, bool hidden)
	{
		ForGloryOnline::GlobalChatClient().SetHidden(uid, hidden);
	}

	bool ChatIsHidden(const std::string& uid)
	{
		return ForGloryOnline::GlobalChatClient().IsHidden(uid);
	}

	std::string ChatIdentityPublicKeyHex()
	{
		return ForGloryOnline::GlobalChatClient().IdentityPublicKeyHex();
	}

	void QuickChatSetOnCss(bool onCss)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_qcOnCss = onCss;
	}

	void QuickChatSetDefaultPhrasesIfEmpty()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_qcPhrases.empty())
			return;
		Detail::g_qcPhrases = {
			"ggs", "one more", "brb", "good luck",
			"well played", "my b", "wait a sec", "last game",
			"nice!", "lol", "whoa", "oof",
			"ready!", "switch chars", "run it back", "thanks!"
		};
	}

	void QuickChatFilterPad(int, uint16_t*) {}

	BrawlOnlineCore::QuickChatView QuickChatTick(std::string& sentTextOut)
	{
		std::lock_guard lk(Detail::g_mtx);
		sentTextOut.clear();
		BrawlOnlineCore::QuickChatView v{};
		v.messages = Detail::g_qcPhrases;
		return v;
	}

	bool QuickChatSendDirect(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		QuickChatSetDefaultPhrasesIfEmpty();
		std::string phrase;
		{
			std::lock_guard lk(Detail::g_mtx);
			const size_t idx = static_cast<size_t>(group) * 4u + static_cast<size_t>(dir);
			if (idx >= Detail::g_qcPhrases.size())
				return false;
			phrase = Detail::g_qcPhrases[idx];
		}
		sentTextOut = phrase;
		return ChatSend(phrase);
	}

	// ---- Persistent RecentCodes (direct-codes.json) ----
	void RecentCodesAdd(const std::string& uid, const std::string& code)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_onlineDir.empty())
			return;
		const std::string norm = smash4_online::persistence::normalize_connect_code(code);
		if (norm.empty())
			return;
		const std::string effUid = uid.empty() ? Detail::g_userIdentity.uid_str : uid;
		auto list = smash4_online::persistence::load_direct_codes(Detail::g_onlineDir, effUid);
		list.erase(std::remove(list.begin(), list.end(), norm), list.end());
		list.insert(list.begin(), norm);
		if (list.size() > 32u)
			list.resize(32u);
		(void)smash4_online::persistence::save_direct_codes(Detail::g_onlineDir, effUid, list);
	}

	std::vector<std::string> RecentCodesList(const std::string& uid)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_onlineDir.empty())
			return {};
		const std::string effUid = uid.empty() ? Detail::g_userIdentity.uid_str : uid;
		return smash4_online::persistence::load_direct_codes(Detail::g_onlineDir, effUid);
	}

	BrawlOnlineCore::RecentCodeSuggestion RecentCodesSuggest(const std::string& uid, const std::string& prefix,
	                                                         uint32_t index, uint8_t scroll)
	{
		BrawlOnlineCore::RecentCodeSuggestion out{};
		const auto all = RecentCodesList(uid);
		if (all.empty())
			return out;
		const std::string normPrefix = smash4_online::persistence::normalize_connect_code(prefix);
		std::vector<std::string> matches;
		for (const auto& c : all)
		{
			if (normPrefix.empty() || c.rfind(normPrefix, 0) == 0)
				matches.push_back(c);
		}
		if (matches.empty())
			return out;
		uint32_t idx = index % static_cast<uint32_t>(matches.size());
		if (scroll == 1u)
			idx = (idx + 1u) % static_cast<uint32_t>(matches.size());
		else if (scroll == 2u)
			idx = (idx == 0u) ? static_cast<uint32_t>(matches.size() - 1u) : (idx - 1u);
		else if (scroll == 3u)
			idx = 0u;
		out.found = true;
		out.index = idx;
		out.code = matches[idx];
		return out;
	}

	// ---- Spectate ----
	void SpectateBeginGame(const std::string& matchId, uint32_t game, bool listed)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::StartSpectateUploaderLocked(matchId, game, listed, nullptr, {});
	}

	void SpectateEndGame()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::StopSpectateUploaderLocked(Detail::g_replayFramesRecorded, true);
	}

	void SpectateAbortWatch()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_spectateWatching = false;
		Detail::StopSpectateUploaderLocked(Detail::g_replayFramesRecorded, false);
	}

	BrawlOnlineCore::SpectateStatus GetSpectateStatus()
	{
		std::lock_guard lk(Detail::g_mtx);
		BrawlOnlineCore::SpectateStatus st{};
		st.watching = Detail::g_spectateWatching;
		st.uploading = Detail::g_spectateUploader.active();
		if (st.uploading)
		{
			const auto stats = Detail::g_spectateUploader.stats();
			if (stats.paused_for_congestion)
				st.summary = "Live spectate paused (congestion)";
			else
				st.summary = "Live spectate stream active (" + std::to_string(stats.chunks_emitted) + " chunks)";
		}
		else if (st.watching)
		{
			st.summary = "Watching live match";
		}
		return st;
	}

	void SetSpectateChunkSink(SpectateChunkSinkFn sink)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_spectateChunkSink = std::move(sink);
	}

	void SetSpectateUploadEnabled(bool enabled)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_spectateUploadEnabled = enabled;
	}

	void SpectatePumpOnce(uint64_t nowUs)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::SpectatePumpOnceLocked(nowUs);
	}

	smash4_online::SpectateUploaderStats GetSpectateUploaderStats()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_spectateUploader.stats();
	}

	// ---- .sm4rep v2 Replay Recording & Playback ----
	bool ReplayBeginGame(const BrawlOnlineCore::ReplaySessionMeta& meta)
	{
		std::lock_guard lk(Detail::g_mtx);
		smash4_online::ReplayMatchMeta rm{};
		rm.format_version = smash4_online::kSm4RepVersionV2;
		rm.sim_version = smash4_online::kSm4RepSimVersion;
		rm.engine_version = smash4_online::kSm4RepEngineVersion;
		rm.mod_abi_version = smash4_online::kSm4RepModAbiVersion;
		rm.game_version = smash4_online::kSmash4GameVersionV304;
		rm.start_unix_ms = Detail::UnixNowMs();
		rm.manifest_sha256 = Detail::g_activeManifestSha256;
		rm.match_id_str = meta.matchId.substr(0u, 36u);
		rm.match_index = meta.gameNumber;
		rm.num_players = 2u;
		rm.local_slot = 0u;
		rm.netplay_mode = smash4_online::ReplayNetplayMode::kUnranked;

		if (!meta.setupJson.empty())
		{
			picojson::value sv;
			if (Hygiene::ValidateJsonNestingDepth(meta.setupJson) &&
			    picojson::parse(sv, meta.setupJson).empty() && sv.is<picojson::object>())
			{
				const auto& o = sv.get<picojson::object>();
				auto num = [&](const char* k, double d) -> double {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
						? it->second.get<double>()
						: d;
				};
				auto bl = [&](const char* k, bool d) -> bool {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : d;
				};
				smash4_online::MatchSetupPacket ms{};
				ms.mode = smash4_online::kMatchModeDirect;
				ms.stage_id = static_cast<uint16_t>(std::clamp(num("stageId", 1.0), 0.0, 65535.0));
				ms.stage_form = static_cast<uint8_t>(std::clamp(num("stageForm", 0.0), 0.0, 255.0));
				ms.stock_count = static_cast<uint8_t>(std::clamp(num("stockCount", 2.0), 1.0, 99.0));
				ms.time_seconds = static_cast<uint16_t>(std::clamp(num("timeMinutes", 6.0), 0.0, 99.0) * 60.0);
				ms.ruleset_bits = smash4_online::kRuleSkipResults;
				if (bl("teamBattle", false))
				{
					ms.ruleset_bits |= smash4_online::kRuleTeamsOn;
					rm.flags |= smash4_online::kReplayFlagTeams;
				}
				if (bl("teamAttack", true))
					ms.ruleset_bits |= smash4_online::kRuleTeamAttack;
				if (bl("allowCustomMiiSize", false))
					ms.ruleset_bits |= smash4_online::kRuleCustomMiiSize;
				if (bl("customSpecialsEnabled", false))
					ms.ruleset_bits |= smash4_online::kRuleCustomsOn;
				const bool allowCustomMiiSize = (ms.ruleset_bits & smash4_online::kRuleCustomMiiSize) != 0u;
				ms.match_index = meta.gameNumber;
				ms.set_game_number = static_cast<uint8_t>(std::clamp<uint32_t>(meta.gameNumber, 1u, smash4_online::kMatchSetupMaxSetGameNumber));
				ms.mod_manifest_sha256 = Detail::g_activeManifestSha256;
				uint64_t parsedSeed = 0ull;
				if (auto it = o.find("matchSeed"); it != o.end() && it->second.is<std::string>())
					parsedSeed = std::strtoull(it->second.get<std::string>().c_str(), nullptr, 10);
				// Invert SplitMix64 derive_match_seed_v1 so S4MS session_seed -> match_seed
				// equals the exact battle RNG seed (parsedSeed) used on both Cemu-Poyo and 4glory-jit.
				auto invertMatchSeedV1 = [](uint64_t targetMatchSeed, uint32_t matchIndex) noexcept -> uint64_t {
					constexpr uint64_t kGolden = 0x9E3779B97F4A7C15ull;
					constexpr uint64_t kInvMulB = 0x319642B2D24D8EC3ull;
					constexpr uint64_t kInvMulA = 0x96DE1B173F119089ull;
					uint64_t z = targetMatchSeed ^ (targetMatchSeed >> 31) ^ (targetMatchSeed >> 62);
					z *= kInvMulB;
					z = z ^ (z >> 27) ^ (z >> 54);
					z *= kInvMulA;
					z = z ^ (z >> 30) ^ (z >> 60);
					return (z - kGolden) ^ (static_cast<uint64_t>(matchIndex) * kGolden);
				};
				if (parsedSeed != 0ull)
				{
					const uint64_t invSession = invertMatchSeedV1(parsedSeed, ms.match_index);
					if (invSession != 0ull && smash4_online::derive_match_seed_v1(invSession, ms.match_index) == parsedSeed)
					{
						ms.session_seed = invSession;
						ms.match_seed = parsedSeed;
					}
					else
					{
						ms.session_seed = (rm.start_unix_ms != 0ull) ? rm.start_unix_ms : 1ull;
						ms.match_seed = smash4_online::derive_match_seed_v1(ms.session_seed, ms.match_index);
					}
				}
				else
				{
					ms.session_seed = (rm.start_unix_ms != 0ull) ? rm.start_unix_ms : 1ull;
					ms.match_seed = smash4_online::derive_match_seed_v1(ms.session_seed, ms.match_index);
				}
				rm.stage_id = ms.stage_id;
				rm.session_seed = ms.session_seed;
				rm.match_seed = ms.match_seed;

				uint8_t activeMask = 0u;
				if (auto it = o.find("players"); it != o.end() && it->second.is<picojson::array>())
				{
					for (const auto& pv : it->second.get<picojson::array>())
					{
						if (!pv.is<picojson::object>())
							continue;
						const auto& po = pv.get<picojson::object>();
						auto pnum = [&](const char* k, double d) -> double {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<double>()) ? pit->second.get<double>() : d;
						};
						auto pbl = [&](const char* k, bool d) -> bool {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<bool>()) ? pit->second.get<bool>() : d;
						};
						const int slot = static_cast<int>(pnum("slot", -1.0));
						if (slot < 0 || slot >= 4 || !pbl("active", false))
							continue;
						activeMask |= static_cast<uint8_t>(1u << slot);
						smash4_online::MatchPlayerSetup mp{};
						mp.slot = static_cast<uint8_t>(slot);
						mp.pad_type = smash4_online::PadType::kGcc;
						mp.fighter_id = static_cast<uint16_t>(pnum("fighterId", 4.0));
						mp.costume_id = static_cast<uint8_t>(pnum("costumeId", 0.0));
						mp.team_id = bl("teamBattle", false)
							? static_cast<uint8_t>(pnum("teamId", 0.0))
							: smash4_online::kMatchTeamNone;
						if (pbl("hasKeyConfig", false))
						{
							if (auto pit = po.find("keyConfig"); pit != po.end() && pit->second.is<std::string>())
							{
								mp.has_s4cp = true;
								Detail::HexToBytesLoose(pit->second.get<std::string>(), mp.key_config.data(), mp.key_config.size());
							}
						}
						ms.players.push_back(mp);

						smash4_online::ReplayPlayerMeta rpm{};
						rpm.port = static_cast<uint8_t>(slot + 1);
						rpm.fighter_id = mp.fighter_id;
						rpm.costume_id = mp.costume_id;
						rpm.team_id = mp.team_id;
						if (pbl("isCpu", false))
							rpm.player_flags |= smash4_online::kReplayPlayerFlagCpu;
						if (auto pit = po.find("nametag"); pit != po.end() && pit->second.is<std::string>())
							rpm.display_name = pit->second.get<std::string>();
						rm.players.push_back(std::move(rpm));

						if (auto mit = po.find("mii"); mit != po.end() && mit->second.is<picojson::object>())
						{
							const auto& mo = mit->second.get<picojson::object>();
							auto mnum = [&](const char* k, double d) -> double {
								auto it2 = mo.find(k);
								return (it2 != mo.end() && it2->second.is<double>()) ? it2->second.get<double>() : d;
							};
							auto mbl = [&](const char* k, bool d) -> bool {
								auto it2 = mo.find(k);
								return (it2 != mo.end() && it2->second.is<bool>()) ? it2->second.get<bool>() : d;
							};
							if (auto hit = mo.find("storeDataHex"); hit != mo.end() && hit->second.is<std::string>())
							{
								smash4_online::SlotMiiEntry sme{};
								sme.slot = static_cast<uint8_t>(slot);
								if (smash4_online::hex_to_bytes_exact(
								        hit->second.get<std::string>(),
								        sme.record.ffl_store_data.data(),
								        sme.record.ffl_store_data.size()))
								{
									sme.record.mii_class = static_cast<uint8_t>(mnum(
										"miiClass",
										(mp.fighter_id >= 1u && mp.fighter_id <= 3u) ? static_cast<double>(mp.fighter_id - 1u) : 0.0));
									sme.record.voice = static_cast<uint8_t>(mnum("voice", 0.0));
									sme.record.hat_id = static_cast<uint16_t>(mnum("hatId", 0.0));
									sme.record.outfit_id = static_cast<uint16_t>(mnum("outfitId", 0.0));
									sme.record.fav_color = static_cast<uint8_t>(mnum("favColor", 0.0));
									sme.record.flags = mbl("customSize", false) ? smash4_online::kMiiSyncFlagCustomSize : 0u;
									if (auto sit = mo.find("specials"); sit != mo.end() && sit->second.is<picojson::array>())
									{
										const auto& sarr = sit->second.get<picojson::array>();
										for (size_t si = 0u; si < 4u && si < sarr.size(); ++si)
										{
											if (sarr[si].is<double>())
											{
												const int v = static_cast<int>(sarr[si].get<double>());
												sme.specials[si] = (v >= 0 && v <= 2) ? static_cast<uint8_t>(v) : 0u;
											}
										}
									}
									if (smash4_online::scrub_custom_mii_sync_record_name(sme.record) &&
									    smash4_online::sanitize_custom_mii_sync_record(sme.record, allowCustomMiiSize))
										rm.mii_entries.push_back(std::move(sme));
								}
							}
						}
					}
				}
				if (ms.players.size() >= 2u)
				{
					std::sort(ms.players.begin(), ms.players.end(), [](const auto& a, const auto& b) {
						return a.slot < b.slot;
					});
					ms.active_player_mask = activeMask;
					rm.num_players = static_cast<uint8_t>(std::clamp<size_t>(ms.players.size(), 2u, static_cast<size_t>(wiiunet::kMaxPlayers)));
					rm.has_match_setup = true;
					rm.match_setup = std::move(ms);
				}
			}
		}

		Detail::g_replayRecorder.begin(rm);
		Detail::g_replayRecording = true;
		Detail::g_replayFramesRecorded = 0u;
		Detail::g_replayMatchId = meta.matchId.empty() ? "smash4" : meta.matchId;
		Detail::g_replayGameNum = meta.gameNumber;
		Detail::StartSpectateUploaderLocked(
			Detail::g_replayMatchId,
			meta.gameNumber,
			meta.listed,
			rm.has_match_setup ? &rm.match_setup : nullptr,
			meta.infoJson);
		return true;
	}

	void ReplayRecordFrame(const BrawlOnlineCore::ReplayFrameRecord& rec)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_replayRecording || !Detail::g_replayRecorder.active())
			return;
		std::array<wiiunet::smash4::Smash4Pad, 4> pads{};
		for (size_t s = 0; s < 4u; ++s)
		{
			if ((rec.portsMask & (1u << s)) == 0u)
				continue;
			const auto& raw = rec.padSlots[s];
			if (raw[0] == 'S')
			{
				if (raw[1] != 0u)
				{
					uint16_t gcButtons = 0u;
					std::memcpy(&gcButtons, raw.data() + 2, sizeof(gcButtons));
					pads[s].buttons = static_cast<uint16_t>(gcButtons & 0x0FFFu);
					pads[s].sx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[4]) - 128, -127, 127));
					pads[s].sy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[5]) - 128, -127, 127));
					pads[s].cx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[6]) - 128, -127, 127));
					pads[s].cy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[7]) - 128, -127, 127));
					pads[s].tl = raw[8];
					pads[s].tr = raw[9];
				}
				else
				{
					uint32_t vpButtons = 0u;
					float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f, tl = 0.0f, tr = 0.0f;
					std::memcpy(&vpButtons, raw.data() + 2, sizeof(vpButtons));
					std::memcpy(&lx, raw.data() + 6, sizeof(float));
					std::memcpy(&ly, raw.data() + 10, sizeof(float));
					std::memcpy(&rx, raw.data() + 14, sizeof(float));
					std::memcpy(&ry, raw.data() + 18, sizeof(float));
					std::memcpy(&tl, raw.data() + 22, sizeof(float));
					std::memcpy(&tr, raw.data() + 26, sizeof(float));
					pads[s].buttons = Detail::MapVpadButtonsToSmash4Hpad(vpButtons);
					pads[s].sx = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(lx, -1.0f, 1.0f) * wiiunet::smash4::kStickMax)),
						-wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
					pads[s].sy = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(ly, -1.0f, 1.0f) * wiiunet::smash4::kStickMax)),
						-wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
					pads[s].cx = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(rx, -1.0f, 1.0f) * wiiunet::smash4::kSubstickMax)),
						-wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
					pads[s].cy = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(ry, -1.0f, 1.0f) * wiiunet::smash4::kSubstickMax)),
						-wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
					pads[s].tl = static_cast<uint8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(tl, 0.0f, 1.0f) * wiiunet::smash4::kTriggerMax)),
						0, wiiunet::smash4::kTriggerMax));
					pads[s].tr = static_cast<uint8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(tr, 0.0f, 1.0f) * wiiunet::smash4::kTriggerMax)),
						0, wiiunet::smash4::kTriggerMax));
				}
			}
		}
		if (Detail::g_replayRecorder.on_confirmed_replay_frame(static_cast<int32_t>(rec.frame), pads, 0ull, rec.checksum))
			++Detail::g_replayFramesRecorded;
		if (Detail::g_spectateUploader.active())
		{
			(void)Detail::g_spectateUploader.OnConfirmedReplayFrame(
				static_cast<int32_t>(rec.frame),
				pads,
				0ull,
				rec.checksum,
				rec.checksum != 0u,
				Detail::g_spectateNumPlayers);
		}
	}

	void ReplayEndGame(const std::string& /*endgJson*/, uint32_t lastFrame)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::StopSpectateUploaderLocked(lastFrame, true);
		if (!Detail::g_replayRecording)
			return;
		Detail::g_replayRecording = false;
		if (Detail::g_onlineDir.empty() || Detail::g_replayFramesRecorded == 0u)
		{
			Detail::g_replayRecorder.reset();
			return;
		}
		smash4_online::ReplayEndSummary summary{};
		summary.final_frame = lastFrame;
		summary.end_flags = smash4_online::kReplayEndFlagCompleted;

		std::vector<uint8_t> bytes;
		std::string err;
		if (!Detail::g_replayRecorder.serialize(summary, bytes, &err))
		{
			Detail::g_replayRecorder.reset();
			return;
		}
		Detail::g_replayRecorder.reset();

		const std::time_t tt = std::time(nullptr);
		std::tm tmBuf{};
#if defined(_WIN32)
		localtime_s(&tmBuf, &tt);
#else
		localtime_r(&tt, &tmBuf);
#endif
		char monthDir[16]{};
		std::snprintf(monthDir, sizeof(monthDir), "%04d-%02d", tmBuf.tm_year + 1900, tmBuf.tm_mon + 1);
		std::string safeMatch;
		for (char c : Detail::g_replayMatchId)
		{
			if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
				safeMatch.push_back(c);
			if (safeMatch.size() >= 24u)
				break;
		}
		if (safeMatch.empty())
			safeMatch = "smash4";

		const std::filesystem::path dir = Detail::g_onlineDir / "replays" / monthDir;
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		const std::string fileName = safeMatch + "_g" + std::to_string(Detail::g_replayGameNum) + "_" +
			std::to_string(static_cast<long long>(tt)) + ".sm4rep";
		const std::filesystem::path finalPath = dir / fileName;
		std::ofstream out(finalPath, std::ios::out | std::ios::binary | std::ios::trunc);
		if (out.is_open())
		{
			out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
			out.flush();
			if (out.good())
				Detail::g_lastReplayPath = finalPath.string();
		}
	}

	bool ReplayLoadForPlayback(const std::string& path, BrawlOnlineCore::LoadedReplay& out, std::string& errOut)
	{
		std::error_code szEc;
		const auto fileSize = std::filesystem::file_size(std::filesystem::path(path), szEc);
		if (szEc)
		{
			errOut = "failed to stat replay file";
			return false;
		}
		if (fileSize == 0ull || fileSize > smash4_online::kMaxReplayFileBytes)
		{
			errOut = "replay file size exceeds 64 MiB safety cap";
			return false;
		}
		std::ifstream f(path, std::ios::in | std::ios::binary);
		if (!f.is_open())
		{
			errOut = "failed to open replay file";
			return false;
		}
		std::vector<uint8_t> bytes(static_cast<size_t>(fileSize));
		f.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		if (static_cast<uint64_t>(f.gcount()) != fileSize)
		{
			errOut = "failed to read replay file";
			return false;
		}
		smash4_online::ParsedSm4Rep parsed{};
		if (!smash4_online::parse_sm4rep_bytes(bytes.data(), bytes.size(), parsed, &errOut))
			return false;
		out = {};
		out.path = path;
		const uint8_t numPlayers = std::clamp<uint8_t>(parsed.meta.num_players, 1u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
		out.portsMask = parsed.meta.has_match_setup && parsed.meta.match_setup.active_player_mask != 0u
			? static_cast<uint8_t>(parsed.meta.match_setup.active_player_mask)
			: static_cast<uint8_t>((1u << numPlayers) - 1u);

		{
			picojson::object o;
			const uint16_t stageId = parsed.meta.has_match_setup
				? parsed.meta.match_setup.stage_id
				: ((parsed.meta.stage_id != smash4_online::kReplayUnknownStage) ? parsed.meta.stage_id : 1u);
			const uint8_t stageForm = parsed.meta.has_match_setup ? parsed.meta.match_setup.stage_form : 0u;
			const uint8_t stockCount = parsed.meta.has_match_setup ? parsed.meta.match_setup.stock_count : 2u;
			const uint8_t timeMinutes = parsed.meta.has_match_setup
				? static_cast<uint8_t>(parsed.meta.match_setup.time_seconds / 60u)
				: 6u;
			const bool teamBattle = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleTeamsOn) != 0u)
				: ((parsed.meta.flags & smash4_online::kReplayFlagTeams) != 0u);
			const bool teamAttack = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleTeamAttack) != 0u)
				: true;
			const bool allowCustomMiiSize = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleCustomMiiSize) != 0u)
				: false;
			const bool customSpecialsEnabled = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleCustomsOn) != 0u)
				: false;
			const uint64_t matchSeed = (parsed.meta.match_seed != 0ull)
				? parsed.meta.match_seed
				: (parsed.meta.has_match_setup ? parsed.meta.match_setup.match_seed : 0ull);

			o["stageId"] = picojson::value(static_cast<double>(stageId));
			o["stageForm"] = picojson::value(static_cast<double>(stageForm));
			o["stockCount"] = picojson::value(static_cast<double>(stockCount));
			o["timeMinutes"] = picojson::value(static_cast<double>(timeMinutes));
			o["teamBattle"] = picojson::value(teamBattle);
			o["teamAttack"] = picojson::value(teamAttack);
			o["allowCustomMiiSize"] = picojson::value(allowCustomMiiSize);
			o["customSpecialsEnabled"] = picojson::value(customSpecialsEnabled);
			o["gcSlotMask"] = picojson::value(static_cast<double>(out.portsMask));
			o["matchSeed"] = picojson::value(std::to_string(matchSeed));

			picojson::array parr;
			const uint8_t slotLimit = (numPlayers > 4u) ? static_cast<uint8_t>(wiiunet::kMaxPlayers) : 4u;
			for (uint8_t s = 0; s < slotLimit; ++s)
			{
				const bool active = ((out.portsMask & (1u << s)) != 0u);
				uint16_t fighterId = active ? 4u : 0xFFu;
				uint8_t costumeId = 0u;
				uint8_t teamId = 0u;
				bool isCpu = false;
				std::string nametag;
				bool hasKc = false;
				std::array<uint8_t, smash4_online::kProfileControlsBytes> kc{};

				if (parsed.meta.has_match_setup)
				{
					for (const auto& mp : parsed.meta.match_setup.players)
					{
						if (mp.slot == s)
						{
							fighterId = mp.fighter_id;
							costumeId = mp.costume_id;
							teamId = (mp.team_id == smash4_online::kMatchTeamNone) ? 0u : mp.team_id;
							hasKc = mp.has_s4cp;
							kc = mp.key_config;
							break;
						}
					}
				}
				const smash4_online::ReplayPlayerMeta* matchedRpm = nullptr;
				for (const auto& candidate : parsed.meta.players)
				{
					if (candidate.port == static_cast<uint8_t>(s + 1u))
					{
						matchedRpm = &candidate;
						break;
					}
				}
				if (!matchedRpm && s < parsed.meta.players.size() && parsed.meta.players[s].port == 0u)
					matchedRpm = &parsed.meta.players[s];
				if (matchedRpm)
				{
					const auto& rpm = *matchedRpm;
					if (fighterId == 4u && rpm.fighter_id != smash4_online::kReplayUnknownFighter)
						fighterId = rpm.fighter_id;
					if (costumeId == 0u && rpm.costume_id != smash4_online::kReplayUnknownCostume)
						costumeId = rpm.costume_id;
					if (rpm.team_id != smash4_online::kReplayNoTeam)
						teamId = rpm.team_id;
					isCpu = ((rpm.player_flags & smash4_online::kReplayPlayerFlagCpu) != 0u);
					nametag = rpm.display_name;
				}

				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["active"] = picojson::value(active);
				po["isCpu"] = picojson::value(isCpu);
				po["fighterId"] = picojson::value(static_cast<double>(fighterId));
				po["costumeId"] = picojson::value(static_cast<double>(costumeId));
				po["teamId"] = picojson::value(static_cast<double>(teamId));
				po["cpuLevel"] = picojson::value(0.0);
				po["padSlot"] = picojson::value(active ? static_cast<double>(9 + s) : -1.0);
				po["nametag"] = picojson::value(nametag);
				po["hasKeyConfig"] = picojson::value(hasKc);
				if (hasKc)
					po["keyConfig"] = picojson::value(Detail::BytesToHexLower(kc.data(), kc.size()));
				for (const auto& sme : parsed.meta.mii_entries)
				{
					if (sme.slot == s)
					{
						picojson::object mo;
						mo["miiClass"] = picojson::value(static_cast<double>(sme.record.mii_class));
						mo["voice"] = picojson::value(static_cast<double>(sme.record.voice));
						mo["hatId"] = picojson::value(static_cast<double>(sme.record.hat_id));
						mo["outfitId"] = picojson::value(static_cast<double>(sme.record.outfit_id));
						mo["favColor"] = picojson::value(static_cast<double>(sme.record.fav_color));
						mo["customSize"] = picojson::value(sme.record.has_custom_size());
						picojson::array spArr;
						for (uint8_t sp : sme.specials)
							spArr.emplace_back(static_cast<double>(sp <= 2u ? sp : 0u));
						mo["specials"] = picojson::value(std::move(spArr));
						mo["storeDataHex"] = picojson::value(
							smash4_online::bytes_to_lower_hex(sme.record.ffl_store_data.data(), sme.record.ffl_store_data.size()));
						po["mii"] = picojson::value(std::move(mo));
						break;
					}
				}
				parr.emplace_back(std::move(po));
			}
			o["players"] = picojson::value(std::move(parr));
			out.setupJson = picojson::value(o).serialize();
		}

		out.frames.reserve(parsed.frames.size());
		for (const auto& fr : parsed.frames)
		{
			BrawlOnlineCore::ReplayFrameRecord dst{};
			dst.frame = static_cast<uint32_t>(std::max<int32_t>(0, fr.frame_index));
			dst.portsMask = out.portsMask;
			dst.checksum = fr.gameplay_crc32;
			for (size_t s = 0; s < 4u && s < parsed.meta.num_players; ++s)
			{
				const auto& pad = fr.slots[s].pad;
				dst.padSlots[s][0] = static_cast<uint8_t>('S');
				dst.padSlots[s][1] = 1u;
				const uint16_t btns = pad.buttons;
				std::memcpy(dst.padSlots[s].data() + 2, &btns, sizeof(btns));
				dst.padSlots[s][4] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sx), 0, 255));
				dst.padSlots[s][5] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sy), 0, 255));
				dst.padSlots[s][6] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cx), 0, 255));
				dst.padSlots[s][7] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cy), 0, 255));
				dst.padSlots[s][8] = pad.tl;
				dst.padSlots[s][9] = pad.tr;
			}
			out.frames.push_back(std::move(dst));
		}
		return true;
	}

	void ReplayGetStats(bool& recording, std::string& lastPath, uint32_t& framesRecorded, uint32_t& spectateChunks)
	{
		std::lock_guard lk(Detail::g_mtx);
		recording = Detail::g_replayRecording;
		lastPath = Detail::g_lastReplayPath;
		framesRecorded = Detail::g_replayFramesRecorded;
		const uint64_t liveChunks = Detail::g_spectateUploader.active()
			? Detail::g_spectateUploader.stats().chunks_emitted
			: static_cast<uint64_t>(Detail::g_spectateLastChunksEmitted);
		spectateChunks = static_cast<uint32_t>(std::min<uint64_t>(liveChunks, UINT32_MAX));
	}

	std::string GetConfiguredRegion()
	{
		std::lock_guard lk(Detail::g_mtx);
		return SanitizeMatchTelemetryRegion(Detail::g_region);
	}

	std::string FormatMatchTelemetryModHash(const std::array<uint8_t, 32>& sha256)
	{
		if (!smash4_online::is_non_zero_manifest(sha256) ||
		    smash4_online::is_canonical_vanilla_manifest(sha256))
		{
			return "vanilla";
		}
		for (const auto& listed : smash4_online::kCanonicalListedModManifests)
		{
			if (sha256 == listed)
				return "4xm";
		}
		return Detail::BytesToHexLower(sha256.data(), sha256.size());
	}

	std::string SanitizeMatchTelemetryRegion(std::string_view raw)
	{
		std::string out;
		out.reserve(std::min<size_t>(raw.size(), 32u));
		for (char ch : raw)
		{
			const unsigned char u = static_cast<unsigned char>(ch);
			const char lower = (u >= 'A' && u <= 'Z') ? static_cast<char>(u - 'A' + 'a') : ch;
			const bool ok = (lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9') ||
				lower == '-' || lower == '_';
			if (!ok)
				continue;
			out.push_back(lower);
			if (out.size() >= 32u)
				break;
		}
		return out;
	}

	std::string NormalizeMatchTelemetryMode(std::string_view raw)
	{
		const std::string lower = Detail::ToLowerAscii(Detail::TrimAscii(raw));
		if (lower == "for_glory_1v1" || lower == "unranked") return "for_glory_1v1";
		if (lower == "for_glory_smash") return "for_glory_smash";
		if (lower == "for_glory_team" || lower == "twos") return "for_glory_team";
		if (lower == "for_fun_smash") return "for_fun_smash";
		if (lower == "for_fun_team") return "for_fun_team";
		if (lower == "with_friends" || lower == "rooms") return "with_friends";
		if (lower == "ranked" || lower == "ranked_1v1") return "ranked";
		if (lower == "direct") return "direct";
		return "for_glory_1v1";
	}

	std::string NormalizeMatchTelemetryRoute(std::string_view raw)
	{
		const std::string lower = Detail::ToLowerAscii(Detail::TrimAscii(raw));
		if (lower == "direct-v4" || lower == "direct-udp") return "direct-v4";
		if (lower == "direct-v6") return "direct-v6";
		if (lower == "relay") return "relay";
		return "unknown";
	}

	std::string NormalizeMatchTelemetryEndReason(std::string_view raw)
	{
		const std::string lower = Detail::ToLowerAscii(Detail::TrimAscii(raw));
		if (lower == "complete") return "complete";
		if (lower == "lras") return "lras";
		if (lower == "desync") return "desync";
		if (lower == "disconnect") return "disconnect";
		if (lower == "timeout") return "timeout";
		return "unknown";
	}

	std::string ResolveMatchTelemetryClientVersion(const char* envOverride)
	{
		bool fromLauncherVer = false;
		const char* raw = (envOverride && envOverride[0]) ? envOverride : Detail::LookupEnv4Glory("CLIENT_VERSION");
		if (!raw || !raw[0])
		{
			raw = Detail::LookupEnv4Glory("LAUNCHER_VERSION");
			fromLauncherVer = (raw && raw[0] != '\0');
		}
		std::string src = (raw && raw[0]) ? Detail::TrimAscii(raw) : std::string(kDefaultClientVersion);
		std::string out;
		out.reserve(std::min<size_t>(src.size() + 16u, 64u));
		for (char ch : src)
		{
			const unsigned char u = static_cast<unsigned char>(ch);
			if (u >= 0x20u && u <= 0x7Eu)
			{
				out.push_back(ch);
				if (out.size() >= 64u)
					break;
			}
		}
		if (out.empty())
			return std::string(kDefaultClientVersion);
		if (fromLauncherVer && out.find('-') == std::string::npos)
		{
			constexpr std::string_view kSuffix = "-cemu-poyo";
			if (out.size() + kSuffix.size() <= 64u)
				out.append(kSuffix);
		}
		return out;
	}

	std::string BuildHttpUserAgent(const char* envOverride)
	{
		return "4Glory/" + ResolveMatchTelemetryClientVersion(envOverride);
	}

	std::wstring BuildHttpUserAgentWide(const char* envOverride)
	{
		const std::string ua = BuildHttpUserAgent(envOverride);
		std::wstring w;
		w.reserve(ua.size());
		for (unsigned char c : ua)
			w.push_back(static_cast<wchar_t>(c));
		return w;
	}

	void RefreshOfficialRulesetsAsync(bool force)
	{
		if (Detail::g_httpStoppingFast.load(std::memory_order_acquire))
			return;
		std::string url;
		std::vector<std::pair<std::string, std::string>> headers;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::g_initialized || Detail::g_officialRulesetsFetchInFlight)
				return;
			const std::string baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			if (baseUrl.empty())
				return;
			Detail::g_officialRulesetsFetchInFlight = true;
			url = baseUrl + "/v1/rulesets/official";
			headers.emplace_back("Accept", "application/json");
			if (!force && !Detail::g_officialRulesetsEtag.empty())
				headers.emplace_back("If-None-Match", Detail::g_officialRulesetsEtag);
		}
		Detail::EnqueueHttpRequestExAsync(
			"GET",
			std::move(url),
			{},
			std::move(headers),
			&Detail::HandleOfficialRulesetsHttpResponse,
			/*timeoutMs=*/4000u);
	}

	uint64_t GetOfficialRulesetsRevision()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_officialRulesets.revision;
	}

	std::string ResolveActiveOfficialGameSlug()
	{
		std::lock_guard lk(Detail::g_mtx);
		const std::string key = Detail::ActiveModRulesetKeyLocked();
		return key.empty() ? std::string("vanilla") : key;
	}

	smash4_online::OfficialModeRulesetEntry GetOfficialModeRuleset(
		std::string_view gameSlug,
		smash4_online::OfficialPlayMode mode)
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::GetOfficialModeRulesetLocked(gameSlug, mode);
	}

	bool ApplyOfficialRulesetsJsonForTest(std::string_view json, std::string_view etag)
	{
		smash4_online::OfficialRulesetsBundle parsed{};
		std::string err;
		if (!smash4_online::parse_official_rulesets_bundle_json(json, parsed, &err))
			return false;
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_officialRulesets = std::move(parsed);
		if (!etag.empty())
			Detail::g_officialRulesetsEtag = std::string(etag);
		else if (!Detail::g_officialRulesets.bundle_hash.empty())
			Detail::g_officialRulesetsEtag = "\"" + Detail::g_officialRulesets.bundle_hash + "\"";
		return true;
	}

	void ResetOfficialRulesetsToDefaultForTest()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_officialRulesets = smash4_online::default_official_rulesets_bundle();
		Detail::g_officialRulesetsEtag.clear();
		Detail::g_officialRulesetsFetchInFlight = false;
	}

	std::string GetResolvedRankedApiBaseUrlForTest()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::ResolveRankedApiBaseUrlLocked();
	}

	bool IsOfficialRulesetsFetchInFlightForTest()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_officialRulesetsFetchInFlight;
	}

	void SetOfficialRulesetsFetchInFlightForTest(bool inFlight)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_officialRulesetsFetchInFlight = inFlight;
	}

	void RefreshServerStatusAsync(bool force)
	{
		if (Detail::g_httpStoppingFast.load(std::memory_order_acquire))
			return;
		std::string url;
		std::vector<std::pair<std::string, std::string>> headers;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::g_initialized || Detail::g_serverStatusFetchInFlight)
				return;
			const uint64_t nowMs = Detail::MonotonicNowMs();
			if (!force && Detail::g_serverStatusPollClock.fetchedMs != 0u &&
			    nowMs >= Detail::g_serverStatusPollClock.fetchedMs &&
			    (nowMs - Detail::g_serverStatusPollClock.fetchedMs) < 30000ull)
			{
				return;
			}
			const std::string baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			if (baseUrl.empty())
				return;
			Detail::g_serverStatusFetchInFlight = true;
			url = baseUrl + "/v1/status";
			headers.emplace_back("Accept", "application/json");
		}
		Detail::EnqueueHttpRequestExAsync(
			"GET",
			std::move(url),
			{},
			std::move(headers),
			&Detail::HandleServerStatusHttpResponse,
			/*timeoutMs=*/4000u);
	}

	UpdateRequiredInfo GetUpdateRequiredInfo(bool inActiveMatch)
	{
		UpdateRequiredInfo info{};
		info.currentVersion = ResolveMatchTelemetryClientVersion();
		std::string minOnline;
		std::string mmRequired;
		{
			std::lock_guard lk(Detail::g_mtx);
			info.launchedViaLauncher = Detail::IsLaunchedViaLauncherLocked();
			info.latestVersion = Detail::g_serverLatestVersion;
			minOnline = Detail::g_serverMinOnlineVersion;
			mmRequired = Detail::g_mmRequiredUpdateVersion;
		}
		if (const char* testMin = Detail::LookupEnv4Glory("TEST_MIN_ONLINE_VERSION"); testMin && testMin[0] != '\0')
		{
			uint8_t maj = 0u, min = 0u, pat = 0u;
			if (ParseSemverTriple(testMin, maj, min, pat))
				minOnline = std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(pat);
		}
		if (inActiveMatch)
			return info;
		if (!mmRequired.empty())
		{
			info.required = true;
			info.requiredVersion = !info.latestVersion.empty() ? info.latestVersion : mmRequired;
			return info;
		}
		if (!minOnline.empty() && EvaluateUpdateRequiredPolicy(info.currentVersion, minOnline, false))
		{
			info.required = true;
			info.requiredVersion = !info.latestVersion.empty() ? info.latestVersion : minOnline;
			return info;
		}
		return info;
	}

	ServiceMaintenanceInfo GetServiceMaintenanceInfo(bool inActiveMatch)
	{
		ServiceMaintenanceInfo info{};
		if (inActiveMatch)
			return info;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (Detail::g_serverMaintenanceActive)
			{
				info.active = true;
				info.message = Detail::g_serverMaintenanceMessage;
				info.eta = Detail::g_serverMaintenanceEta;
			}
			else if (Detail::g_mmMaintenanceActive)
			{
				info.active = true;
				info.eta = Detail::g_mmMaintenanceEta;
			}
		}
		if (const char* testMsg = Detail::LookupEnv4Glory("TEST_MAINTENANCE_NOTICE"); testMsg && testMsg[0] != '\0')
		{
			const std::string cleanMsg = SanitizeMaintenancePopupField(testMsg, 200u);
			if (!cleanMsg.empty())
			{
				info.active = true;
				info.message = cleanMsg;
				if (const char* testEta = Detail::LookupEnv4Glory("TEST_MAINTENANCE_ETA"); testEta && testEta[0] != '\0')
					info.eta = SanitizeMaintenancePopupField(testEta, 64u);
			}
		}
		return info;
	}

	bool TriggerUpdateAndRequestClose(std::string_view requiredVersion)
	{
		std::function<void()> closeCb;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::IsLaunchedViaLauncherLocked())
				return false;
			std::string cleanVer;
			uint8_t maj = 0u, min = 0u, pat = 0u;
			if (ParseSemverTriple(requiredVersion, maj, min, pat))
				cleanVer = std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(pat);
			else if (!Detail::g_serverLatestVersion.empty())
				cleanVer = Detail::g_serverLatestVersion;
			else if (!Detail::g_serverMinOnlineVersion.empty())
				cleanVer = Detail::g_serverMinOnlineVersion;
			else if (!Detail::g_mmRequiredUpdateVersion.empty())
				cleanVer = Detail::g_mmRequiredUpdateVersion;
			Detail::g_requestUpdateLatched = true;
			Detail::g_requestUpdateVersion = cleanVer;
			Detail::WriteGameStatusLocked(true);
			closeCb = Detail::g_cleanCloseCallback;
			Detail::EmitLog("[ForGlory:Update] Latched requestUpdate=true (version=" +
				(cleanVer.empty() ? std::string("latest") : cleanVer) +
				(closeCb ? ") and closing Cemu cleanly" : ") WARNING: clean-close callback not registered"));
		}
		if (closeCb)
			closeCb();
		return true;
	}

	void RegisterCleanCloseCallback(std::function<void()> cb)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_cleanCloseCallback = std::move(cb);
	}

	bool ApplyServerStatusJsonForTest(std::string_view json)
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::ParseServerStatusJsonLocked(json);
	}

	void NoteMmUpdateRequiredForTest(std::string_view detail)
	{
		std::string ver;
		if (ParseUpdateRequiredFromMmDetail(detail, ver))
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_mmRequiredUpdateVersion = std::move(ver);
		}
	}

	void NoteMmMaintenanceForTest(std::string_view detail)
	{
		std::string eta;
		if (ParseMaintenanceFromMmDetail(detail, eta))
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_mmMaintenanceActive = true;
			if (!eta.empty())
				Detail::g_mmMaintenanceEta = std::move(eta);
		}
	}

	void SetLauncherModeForTest(std::optional<bool> overrideLauncherMode)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_launcherModeTestOverride = overrideLauncherMode;
	}

	void ResetUpdateRequiredStateForTest()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_serverMinOnlineVersion.clear();
		Detail::g_serverLatestVersion.clear();
		Detail::g_mmRequiredUpdateVersion.clear();
		Detail::g_serverMaintenanceActive = false;
		Detail::g_serverMaintenanceMessage.clear();
		Detail::g_serverMaintenanceEta.clear();
		Detail::g_mmMaintenanceActive = false;
		Detail::g_mmMaintenanceEta.clear();
		Detail::g_serverStatusFetchInFlight = false;
		Detail::g_serverStatusPollClock.fetchedMs = 0u;
		Detail::g_requestUpdateLatched = false;
		Detail::g_requestUpdateVersion.clear();
		Detail::g_seenLauncherIpcThisRun = false;
		Detail::g_launcherModeTestOverride.reset();
		Detail::g_cleanCloseCallback = nullptr;
	}

	std::string BuildMatchTelemetryMatchId(std::string_view baseMatchId, uint32_t gameNumber, uint64_t matchSeed)
	{
		auto isSafeId = [](char c) noexcept {
			const unsigned char u = static_cast<unsigned char>(c);
			return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') ||
				c == '-' || c == '_' || c == '.' || c == ':';
		};
		std::string clean;
		clean.reserve(std::min<size_t>(baseMatchId.size(), 112u));
		for (char c : baseMatchId)
		{
			if (isSafeId(c))
			{
				clean.push_back(c);
				if (clean.size() >= 112u)
					break;
			}
		}
		const uint32_t gn = std::max<uint32_t>(1u, gameNumber);
		if (clean.empty())
		{
			char seedBuf[48]{};
			std::snprintf(seedBuf, sizeof(seedBuf), "direct-%016llx",
				static_cast<unsigned long long>(matchSeed));
			clean = seedBuf;
		}
		return clean + ":g" + std::to_string(gn);
	}

	std::string BuildMatchTelemetryJson(const MatchTelemetryPayload& payload)
	{
		auto sanitizeId = [](std::string_view raw, size_t maxLen) {
			std::string out;
			out.reserve(std::min<size_t>(raw.size(), maxLen));
			for (char c : raw)
			{
				const unsigned char u = static_cast<unsigned char>(c);
				const bool ok = (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') ||
					c == '-' || c == '_' || c == '.' || c == ':';
				if (!ok)
					continue;
				out.push_back(c);
				if (out.size() >= maxLen)
					break;
			}
			return out;
		};
		auto sanitizePrintable = [](std::string_view raw, size_t maxLen) {
			std::string out;
			out.reserve(std::min<size_t>(raw.size(), maxLen));
			for (char c : raw)
			{
				const unsigned char u = static_cast<unsigned char>(c);
				if (u < 0x20u || u > 0x7Eu)
					continue;
				out.push_back(c);
				if (out.size() >= maxLen)
					break;
			}
			return out;
		};

		const std::string matchId = sanitizeId(payload.matchId, 128u);
		if (matchId.empty())
			return {};

		const std::string mode = NormalizeMatchTelemetryMode(payload.mode);
		const std::string modHash = sanitizeId(payload.modHash, 64u);
		const std::string region = SanitizeMatchTelemetryRegion(payload.region);
		const std::string clientVersion = payload.clientVersion.empty()
			? ResolveMatchTelemetryClientVersion()
			: sanitizePrintable(payload.clientVersion, 64u);
		const std::string route = NormalizeMatchTelemetryRoute(payload.route);
		const std::string endReason = NormalizeMatchTelemetryEndReason(payload.endReason);

		const int64_t rttMs = std::clamp<int64_t>(payload.rttMs, 0, 60000);
		const int64_t jitterMs = std::clamp<int64_t>(payload.jitterMs, 0, 60000);
		const int64_t delayFrames = std::clamp<int64_t>(payload.delayFrames, 0, 30);
		const int64_t framesPlayed = static_cast<int64_t>(std::min<uint64_t>(payload.framesPlayed, 10000000u));
		const int64_t rollbacks = static_cast<int64_t>(std::min<uint64_t>(payload.rollbacks, 10000000u));
		const int64_t avgDepthX100 = static_cast<int64_t>(std::min<uint64_t>(payload.avgDepthX100, 6000u));
		const int64_t maxDepth = static_cast<int64_t>(std::min<uint64_t>(payload.maxDepth, 60u));
		const int64_t stalls = static_cast<int64_t>(std::min<uint64_t>(payload.stalls, 1000000u));

		picojson::object o;
		o["matchId"] = picojson::value(matchId);
		o["mode"] = picojson::value(mode);
		o["modHash"] = picojson::value(modHash);
		o["region"] = picojson::value(region);
		o["clientVersion"] = picojson::value(clientVersion);

		o["route"] = picojson::value(route);
		o["switchedToDirect"] = picojson::value(payload.switchedToDirect);
		o["rttMs"] = picojson::value(static_cast<double>(rttMs));
		if (payload.relayLegMs.has_value())
			o["relayLegMs"] = picojson::value(static_cast<double>(std::clamp<int32_t>(*payload.relayLegMs, 0, 60000)));
		else
			o["relayLegMs"] = picojson::value();
		o["jitterMs"] = picojson::value(static_cast<double>(jitterMs));
		o["delayFrames"] = picojson::value(static_cast<double>(delayFrames));

		o["framesPlayed"] = picojson::value(static_cast<double>(framesPlayed));
		o["rollbacks"] = picojson::value(static_cast<double>(rollbacks));
		o["avgDepthX100"] = picojson::value(static_cast<double>(avgDepthX100));
		o["maxDepth"] = picojson::value(static_cast<double>(maxDepth));
		o["stalls"] = picojson::value(static_cast<double>(stalls));
		o["endReason"] = picojson::value(endReason);

		auto putOptCounter = [&](const char* key, const std::optional<uint64_t>& val, uint64_t maxVal) {
			if (val.has_value())
				o[key] = picojson::value(static_cast<double>(std::min<uint64_t>(*val, maxVal)));
			else
				o[key] = picojson::value();
		};
		putOptCounter("audioPlays", payload.audioPlays, 1000000000u);
		putOptCounter("audioBgmDefers", payload.audioBgmDefers, 1000000000u);
		putOptCounter("audioRingUnderruns", payload.audioRingUnderruns, 1000000000u);
		putOptCounter("audioLeakedPins", payload.audioLeakedPins, 1000000000u);
		putOptCounter("shaderRuntimeCompiled", payload.shaderRuntimeCompiled, 1000000000u);
		putOptCounter("shaderSyncStalls", payload.shaderSyncStalls, 1000000000u);
		putOptCounter("shaderAsyncSkips", payload.shaderAsyncSkips, 1000000000u);
		putOptCounter("shaderMaxCompileUs", payload.shaderMaxCompileUs, 60000000u);

		// Optional desync attribution diagnostics (Locked Contract A: canonical snake_case keys)
		if (payload.desyncFrame.has_value())
			o["desync_frame"] = picojson::value(static_cast<double>(std::min<uint32_t>(*payload.desyncFrame, 10000000u)));
		else
			o["desync_frame"] = picojson::value();
		if (payload.stageId.has_value())
			o["stage_id"] = picojson::value(static_cast<double>(*payload.stageId));
		else
			o["stage_id"] = picojson::value();
		if (payload.stageForm.has_value())
			o["stage_form"] = picojson::value(static_cast<double>(std::min<uint8_t>(*payload.stageForm, 1u)));
		else
			o["stage_form"] = picojson::value();
		if (payload.digestMismatchMask.has_value())
			o["digest_mismatch_mask"] = picojson::value(static_cast<double>(std::min<uint32_t>(*payload.digestMismatchMask, 0xFFFFu)));
		else
			o["digest_mismatch_mask"] = picojson::value();

		const std::string json = picojson::value(o).serialize();
		if (json.size() > kMatchTelemetryMaxJsonBytes)
			return {};
		return json;
	}

	void SetMatchTelemetrySinkForTest(MatchTelemetryTestSinkFn sink)
	{
		std::lock_guard lk(Detail::g_telemetryTestSinkMtx);
		Detail::g_telemetryTestSink = std::move(sink);
	}

	bool SubmitMatchTelemetryAsync(const MatchTelemetryPayload& payload)
	{
		if (Detail::g_httpStoppingFast.load(std::memory_order_acquire))
			return false;

		const std::string bodyJson = BuildMatchTelemetryJson(payload);
		if (bodyJson.empty())
			return false;

		std::string url;
		std::vector<std::pair<std::string, std::string>> headers;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::g_initialized ||
			    Detail::g_userIdentity.uid_str.empty() ||
			    Detail::g_userIdentity.play_key.empty())
			{
				return false;
			}
			const std::string baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			if (baseUrl.empty())
				return false;
			url = baseUrl + "/v1/matches/telemetry";
			headers = Detail::BuildRankedHeadersLocked(/*isPost=*/true);
		}

		MatchTelemetryTestSinkFn testSink;
		{
			std::lock_guard lk(Detail::g_telemetryTestSinkMtx);
			testSink = Detail::g_telemetryTestSink;
		}
		if (testSink)
		{
			testSink(url, bodyJson, headers);
			return true;
		}

		// One-shot fire-and-forget post on background worker thread with short timeout (2000 ms).
		// Drops cleanly on offline/shutdown without ever blocking gameplay, CSS, or Cemu exit.
		Detail::EnqueueHttpRequestAsync(
			"POST",
			std::move(url),
			bodyJson,
			std::move(headers),
			[](smash4_online::HttpPostResponse resp) {
				if (!resp.transport_ok || resp.http_status < 200 || resp.http_status >= 300)
				{
					Detail::EmitLog("[ForGlory:Telemetry] POST /v1/matches/telemetry dropped (status=" +
						std::to_string(resp.http_status) +
						(resp.error.empty() ? std::string{} : (" err=" + resp.error)) + ")");
				}
			},
			/*timeoutMs=*/2000u);
		return true;
	}
} // namespace ForGloryOnline::CoreBackend
