#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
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
		std::string g_lastPendingRankedMatchId;
		uint64_t g_rankedResultPollGen = 1u;
		uint64_t g_rankedResultPollToken = 1u;
		bool g_rankedResultSettledThisGen = false;
		bool g_rankedResultPollActive = false;
		std::string g_rankedResultPollMatchId;
		uint64_t g_rankedResultPollActiveGen = 0u;
		uint64_t g_rankedResultLastFetchMs = 0u;
		uint64_t g_rankedProfileRefreshInFlightGen = 0u;
		uint64_t g_rankedProfileLastFetchMs = 0u;
		int g_rankedLocalSlot = 0;
		bool g_rankedEnteredStageSelect = false;
		bool g_rankedGame1Live = false;
		std::atomic<bool> g_rankedGame1LiveAtomic{ false };
		uint32_t g_rankedGamesCompleted = 0u;
		uint64_t g_rankedStartedAtMs = 0u;
		bool g_rankedAbortReported = false;
		BrawlOnlineCore::RankedRankInfo g_rankedRankInfo{};
		std::atomic<bool> g_rankedDelayedPollCancelPending{ false };

		std::string ActiveRankedLadderSlugLocked()
		{
			const std::string key = ActiveModRulesetKeyLocked();
			if (key.empty() || key == "smash4" || key == "default")
				return std::string("vanilla");
			return key;
		}

		void ResetRankedEloStateLocked()
		{
			g_rankedRankInfo = {};
			g_lastPendingRankedMatchId.clear();
			g_rankedResultSettledThisGen = false;
			g_rankedResultPollActive = false;
			g_rankedResultPollMatchId.clear();
			g_rankedResultPollActiveGen = 0u;
			g_rankedResultLastFetchMs = 0u;
			g_rankedProfileRefreshInFlightGen = 0u;
			g_rankedProfileLastFetchMs = 0u;
			++g_rankedResultPollGen;
			++g_rankedResultPollToken;
			g_rankedDelayedPollCancelPending.store(true, std::memory_order_release);
		}

		void FlushPendingRankedPollCancelUnlocked() noexcept
		{
			if (g_rankedDelayedPollCancelPending.exchange(false, std::memory_order_acq_rel))
				CancelDelayedRankedResultPolls(0u);
		}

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

			struct DelayedHttpJob
			{
				std::chrono::steady_clock::time_point dueAt{};
				uint64_t rankedPollGen = 0u;
				PendingHttpJob job{};
			};

			std::mutex g_httpMtx;
			std::condition_variable g_httpCv;
			std::deque<PendingHttpJob> g_httpQueue;
			std::vector<DelayedHttpJob> g_delayedHttpJobs;
			uint64_t g_delayedHttpSeq = 0ull;
			uint64_t g_httpQueueEvictedCount = 0ull;
			bool g_httpStop = false;
			bool g_httpDrainingStop = false;
			std::atomic<bool> g_httpStoppingFast{ false };
			std::thread g_httpWorker;
			std::vector<uint32_t> g_rankedResultBackoffOverrideMs;
#if defined(_WIN32)
			std::mutex g_httpHandleMtx;
			HINTERNET g_activeHttpSession = nullptr;
			HINTERNET g_activeHttpConnect = nullptr;
			HINTERNET g_activeHttpRequest = nullptr;
			bool g_activeHttpAllowCancelOnStop = true;
#endif
			std::mutex g_telemetryTestSinkMtx;
			MatchTelemetryTestSinkFn g_telemetryTestSink;
			std::mutex g_publicCasualReportTestSinkMtx;
			PublicCasualReportTestSinkFn g_publicCasualReportTestSink;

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
		std::function<GcAdapterPollStatsSnapshot()> g_gcAdapterPollStatsProvider;
		WindowFocusIpcState g_windowFocusIpc{};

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
						for (;;)
						{
							if (!g_httpStop && !g_delayedHttpJobs.empty())
							{
								const auto now = std::chrono::steady_clock::now();
								auto it = g_delayedHttpJobs.begin();
								while (it != g_delayedHttpJobs.end())
								{
									if (it->dueAt <= now)
									{
										if (g_httpQueue.size() >= 32u)
										{
											g_httpQueue.pop_front();
											++g_httpQueueEvictedCount;
										}
										g_httpQueue.push_back(std::move(it->job));
										it = g_delayedHttpJobs.erase(it);
									}
									else
									{
										++it;
									}
								}
							}

							if (!g_httpQueue.empty())
							{
								job = std::move(g_httpQueue.front());
								g_httpQueue.pop_front();
								break;
							}
							if (g_httpStop)
								return;
							if (!g_delayedHttpJobs.empty())
							{
								auto nextDue = g_delayedHttpJobs.front().dueAt;
								for (const auto& dj : g_delayedHttpJobs)
								{
									if (dj.dueAt < nextDue)
										nextDue = dj.dueAt;
								}
								const uint64_t seenSeq = g_delayedHttpSeq;
								g_httpCv.wait_until(lk, nextDue, [seenSeq] {
									return g_httpStop || !g_httpQueue.empty() || g_delayedHttpSeq != seenSeq;
								});
								continue;
							}
							g_httpCv.wait(lk, [] {
								return g_httpStop || !g_httpQueue.empty() || !g_delayedHttpJobs.empty();
							});
						}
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

			std::vector<uint32_t> GetRankedResultBackoffScheduleLocked()
			{
				if (!g_rankedResultBackoffOverrideMs.empty())
					return g_rankedResultBackoffOverrideMs;
				// Covers typical 1-3s opponent report lag plus the 2-minute unilateral
				// opponent_left settlement grace window (~3m57s total).
				return { 1500u, 3000u, 6000u, 12000u, 25000u, 60000u, 130000u };
			}

			void EnqueueDelayedHttpRequestAsync(uint32_t delayMs,
			                                    uint64_t rankedPollGen,
			                                    std::string method,
			                                    std::string url,
			                                    std::string bodyJson,
			                                    std::vector<std::pair<std::string, std::string>> headers,
			                                    std::function<void(smash4_online::HttpPostResponse)> cb,
			                                    uint32_t timeoutMs = 5000u)
			{
				if (delayMs == 0u)
				{
					EnqueueHttpRequestAsync(std::move(method), std::move(url), std::move(bodyJson),
						std::move(headers), std::move(cb), timeoutMs);
					return;
				}
				std::lock_guard lk(g_httpMtx);
				if (g_httpDrainingStop)
					return;
				if (g_httpStop)
				{
					if (g_httpWorker.joinable())
						return;
					g_httpStop = false;
					g_httpStoppingFast.store(false, std::memory_order_release);
				}
				if (g_delayedHttpJobs.size() >= 16u)
					g_delayedHttpJobs.erase(g_delayedHttpJobs.begin());
				DelayedHttpJob dj{};
				dj.dueAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs);
				dj.rankedPollGen = rankedPollGen;
				dj.job = PendingHttpJob{
					std::move(method), std::move(url), std::move(bodyJson), std::move(headers), std::move(cb), {}, timeoutMs
				};
				g_delayedHttpJobs.push_back(std::move(dj));
				++g_delayedHttpSeq;
				if (!g_httpWorker.joinable())
					g_httpWorker = std::thread(&HttpWorkerLoop);
				g_httpCv.notify_one();
			}

			void ScheduleRankedProfileRefresh(const std::string& baseUrl,
			                                  const std::string& uid,
			                                  const std::string& ladder,
			                                  uint64_t pollGen,
			                                  std::vector<std::pair<std::string, std::string>> headers,
			                                  bool force)
			{
				if (baseUrl.empty() || uid.empty())
					return;
				{
					std::lock_guard lk(g_mtx);
					if (pollGen != g_rankedResultPollGen || g_rankedResultSettledThisGen)
						return;
					if (g_rankedProfileRefreshInFlightGen == pollGen)
						return;
					const uint64_t nowMs = MonotonicNowMs();
					if (!force && g_rankedProfileLastFetchMs != 0u && nowMs >= g_rankedProfileLastFetchMs &&
					    (nowMs - g_rankedProfileLastFetchMs) < 5000u)
						return;
					g_rankedProfileRefreshInFlightGen = pollGen;
					g_rankedProfileLastFetchMs = nowMs;
				}
				const std::string effLadder = ladder.empty() ? std::string("vanilla") : ladder;
				std::string url = baseUrl + "/v1/profiles/" + UrlEncodeQuery(uid) +
					"?profile=" + UrlEncodeQuery(effLadder);
				EnqueueHttpRequestAsync("GET", std::move(url), {}, std::move(headers),
					[effLadder, pollGen](smash4_online::HttpPostResponse resp) {
						bool hasRankedObj = false;
						float profileRating = 0.0f;
						bool hasRating = false;
						uint32_t setsPlayed = 0u;
						bool hasSetsPlayed = false;
						if (resp.transport_ok && resp.http_status >= 200 && resp.http_status < 300 && !resp.body.empty())
						{
							picojson::value v;
							if (Hygiene::ValidateJsonNestingDepth(resp.body) &&
							    picojson::parse(v, resp.body).empty() && v.is<picojson::object>())
							{
								const auto& root = v.get<picojson::object>();
								if (auto itRk = root.find("ranked"); itRk != root.end() && itRk->second.is<picojson::object>())
								{
									hasRankedObj = true;
									const auto& rkObj = itRk->second.get<picojson::object>();
									if (auto itR = rkObj.find("rating"); itR != rkObj.end() && itR->second.is<double>())
									{
										const double rVal = itR->second.get<double>();
										if (std::isfinite(rVal) && rVal > 0.0)
										{
											profileRating = static_cast<float>(rVal);
											hasRating = true;
										}
									}
									if (auto itS = rkObj.find("setsPlayed"); itS != rkObj.end() && itS->second.is<double>())
									{
										const double sVal = itS->second.get<double>();
										if (std::isfinite(sVal) && sVal >= 0.0)
										{
											setsPlayed = static_cast<uint32_t>(sVal);
											hasSetsPlayed = true;
										}
									}
								}
							}
						}
						bool applied = false;
						{
							std::lock_guard lk(g_mtx);
							if (g_rankedProfileRefreshInFlightGen == pollGen)
								g_rankedProfileRefreshInFlightGen = 0u;
							if (pollGen != g_rankedResultPollGen || g_rankedResultSettledThisGen)
								return;
							if (hasRating)
							{
								g_rankedRankInfo.state = 2u;
								g_rankedRankInfo.rating = profileRating;
								if (hasSetsPlayed)
									g_rankedRankInfo.setsPlayed = setsPlayed;
								// Profile refresh has no per-set delta; never leave a stale delta badge.
								g_rankedRankInfo.hasChange = false;
								g_rankedRankInfo.change = 0.0f;
								applied = true;
							}
							else if (hasRankedObj)
							{
								// Unplaced player (e.g. rating: null, setsPlayed < 5): update setsPlayed
								// and clear any stale placed rating from another ladder/account.
								g_rankedRankInfo.state = 0u;
								g_rankedRankInfo.rating = 0.0f;
								g_rankedRankInfo.setsPlayed = hasSetsPlayed ? setsPlayed : 0u;
								g_rankedRankInfo.hasChange = false;
								g_rankedRankInfo.change = 0.0f;
								applied = true;
							}
						}
						if (applied)
						{
							char buf[144]{};
							if (hasRating)
							{
								std::snprintf(buf, sizeof(buf),
									"[ForGlory:Ranked] profile rating refreshed (ladder=%s, gen=%llu, rating=%.1f, sets=%u)",
									effLadder.c_str(), static_cast<unsigned long long>(pollGen),
									static_cast<double>(profileRating), static_cast<unsigned>(setsPlayed));
							}
							else
							{
								std::snprintf(buf, sizeof(buf),
									"[ForGlory:Ranked] profile unplaced refreshed (ladder=%s, gen=%llu, sets=%u)",
									effLadder.c_str(), static_cast<unsigned long long>(pollGen),
									static_cast<unsigned>(setsPlayed));
							}
							EmitLog(buf);
						}
					},
					4000u);
			}

			void DispatchRankedResultAttempt(const std::string& baseUrl,
			                                 const std::string& matchId,
			                                 const std::string& uid,
			                                 const std::string& playKey,
			                                 std::vector<std::pair<std::string, std::string>> headers,
			                                 const std::string& ladder,
			                                 uint64_t pollGen,
			                                 uint64_t pollToken,
			                                 size_t nextRetryIdx,
			                                 uint32_t delayMs,
			                                 bool allowRetry,
			                                 uint32_t attemptNumber)
			{
				if (baseUrl.empty() || matchId.empty() || uid.empty())
					return;
				std::string url = baseUrl + "/v1/ranked/result?matchId=" + UrlEncodeQuery(matchId) +
					"&uid=" + UrlEncodeQuery(uid);
				if (!playKey.empty())
					url += "&playKey=" + UrlEncodeQuery(playKey);
				EnqueueDelayedHttpRequestAsync(delayMs, pollGen, "GET", std::move(url), {}, headers,
					[baseUrl, matchId, uid, playKey, headers, ladder, pollGen, pollToken, nextRetryIdx, allowRetry, attemptNumber](
						smash4_online::HttpPostResponse resp) {
						if (g_httpStoppingFast.load(std::memory_order_acquire))
							return;

						// Stop immediately on permanent client errors (400/401/403/404).
						if (resp.transport_ok &&
						    (resp.http_status == 400 || resp.http_status == 401 ||
						     resp.http_status == 403 || resp.http_status == 404))
						{
							bool cleared = false;
							{
								std::lock_guard lk(g_mtx);
								if (pollGen == g_rankedResultPollGen && pollToken == g_rankedResultPollToken)
								{
									g_rankedResultLastFetchMs = MonotonicNowMs();
									g_rankedResultPollActive = false;
									g_rankedResultPollMatchId.clear();
									if (g_lastPendingRankedMatchId == matchId)
										g_lastPendingRankedMatchId.clear();
									cleared = true;
								}
							}
							if (cleared)
							{
								CancelDelayedRankedResultPolls(0u);
								EmitLog("[ForGlory:Ranked] result poll stopped on HTTP " +
									std::to_string(resp.http_status) + " (matchId=" + matchId +
									", gen=" + std::to_string(pollGen) + ")");
							}
							return;
						}

						bool settled = false;
						float ratingAfter = 0.0f;
						bool hasRating = false;
						float delta = 0.0f;
						bool hasDelta = false;
						if (resp.transport_ok && resp.http_status >= 200 && resp.http_status < 300 && !resp.body.empty())
						{
							picojson::value v;
							if (Hygiene::ValidateJsonNestingDepth(resp.body) &&
							    picojson::parse(v, resp.body).empty() && v.is<picojson::object>())
							{
								const auto& o = v.get<picojson::object>();
								const auto itSettled = o.find("settled");
								if (itSettled != o.end() && itSettled->second.is<bool>() && itSettled->second.get<bool>())
								{
									settled = true;
									if (auto it = o.find("ratingAfter"); it != o.end() && it->second.is<double>())
									{
										const double rVal = it->second.get<double>();
										if (std::isfinite(rVal))
										{
											ratingAfter = static_cast<float>(rVal);
											hasRating = true;
										}
									}
									if (auto it = o.find("delta"); it != o.end() && it->second.is<double>())
									{
										const double dVal = it->second.get<double>();
										if (std::isfinite(dVal))
										{
											delta = static_cast<float>(dVal);
											hasDelta = true;
										}
									}
								}
							}
						}

						if (settled)
						{
							bool applied = false;
							uint64_t curGen = 0u;
							{
								std::lock_guard lk(g_mtx);
								curGen = g_rankedResultPollGen;
								if (pollGen == g_rankedResultPollGen)
								{
									if (hasRating)
									{
										g_rankedRankInfo.state = 2u;
										g_rankedRankInfo.rating = ratingAfter;
										g_rankedRankInfo.setsPlayed = std::max<uint32_t>(1u, g_rankedRankInfo.setsPlayed + 1u);
										g_rankedRankInfo.hasChange = hasDelta;
										g_rankedRankInfo.change = hasDelta ? delta : 0.0f;
									}
									g_rankedSetOver = true;
									g_rankedResultSettledThisGen = true;
									if (g_lastPendingRankedMatchId == matchId)
										g_lastPendingRankedMatchId.clear();
									g_rankedResultPollActive = false;
									g_rankedResultPollMatchId.clear();
									applied = true;
								}
							}
							if (applied)
							{
								CancelDelayedRankedResultPolls(0u);
								char buf[160]{};
								std::snprintf(buf, sizeof(buf),
									"[ForGlory:Ranked] result settled (matchId=%s, gen=%llu, attempt=%u, rating=%.1f, delta=%+.1f)",
									matchId.c_str(), static_cast<unsigned long long>(pollGen),
									static_cast<unsigned>(attemptNumber),
									static_cast<double>(ratingAfter),
									hasDelta ? static_cast<double>(delta) : 0.0);
								EmitLog(buf);
							}
							else
							{
								EmitLog("[ForGlory:Ranked] ignored stale result response (matchId=" + matchId +
									", gen=" + std::to_string(pollGen) +
									", curGen=" + std::to_string(curGen) + ")");
							}
							return;
						}

						bool willRetry = false;
						uint32_t nextDelayMs = 0u;
						bool triggerProfileFallback = false;
						{
							std::lock_guard lk(g_mtx);
							if (pollGen != g_rankedResultPollGen || pollToken != g_rankedResultPollToken)
								return;
							g_rankedResultLastFetchMs = MonotonicNowMs();
							const auto backoff = GetRankedResultBackoffScheduleLocked();
							if (allowRetry && nextRetryIdx < backoff.size())
							{
								nextDelayMs = backoff[nextRetryIdx];
								willRetry = true;
							}
							else
							{
								g_rankedResultPollActive = false;
								g_rankedResultPollMatchId.clear();
								if (!allowRetry && g_lastPendingRankedMatchId == matchId)
									g_lastPendingRankedMatchId.clear();
								triggerProfileFallback = !g_rankedResultSettledThisGen;
							}
						}

						if (willRetry)
						{
							EmitLog("[ForGlory:Ranked] result pending (matchId=" + matchId +
								", gen=" + std::to_string(pollGen) +
								", attempt=" + std::to_string(attemptNumber) +
								", http=" + std::to_string(resp.http_status) +
								") -> retry in " + std::to_string(nextDelayMs) + "ms");
							DispatchRankedResultAttempt(baseUrl, matchId, uid, playKey, headers, ladder,
								pollGen, pollToken, nextRetryIdx + 1u, nextDelayMs, allowRetry, attemptNumber + 1u);
						}
						else
						{
							EmitLog("[ForGlory:Ranked] result poll finished unsettled (matchId=" + matchId +
								", gen=" + std::to_string(pollGen) +
								", attempts=" + std::to_string(attemptNumber) +
								", allowRetry=" + std::to_string(allowRetry ? 1 : 0) + ")");
							if (triggerProfileFallback)
								ScheduleRankedProfileRefresh(baseUrl, uid, ladder, pollGen, headers, /*force=*/true);
						}
					},
					5000u);
			}

			void ScheduleRankedResultPoll(const std::string& baseUrl,
			                              const std::string& matchId,
			                              const std::string& uid,
			                              const std::string& playKey,
			                              std::vector<std::pair<std::string, std::string>> headers,
			                              uint64_t expectedPollGen,
			                              bool immediateFirst,
			                              bool allowRetry,
			                              const char* reason,
			                              bool forceSupersedeSameMatch)
			{
				if (baseUrl.empty() || matchId.empty() || uid.empty())
					return;
				uint64_t pollGen = 0u;
				uint64_t pollToken = 0u;
				std::string ladder;
				std::vector<uint32_t> backoff;
				{
					std::lock_guard lk(g_mtx);
					if (expectedPollGen != 0u && expectedPollGen != g_rankedResultPollGen)
						return;
					pollGen = g_rankedResultPollGen;
					if (g_rankedResultSettledThisGen)
						return;
					if (!forceSupersedeSameMatch &&
					    g_rankedResultPollActive &&
					    g_rankedResultPollMatchId == matchId &&
					    g_rankedResultPollActiveGen == pollGen)
						return;
					g_lastPendingRankedMatchId = matchId;
					g_rankedResultPollActive = true;
					g_rankedResultPollMatchId = matchId;
					g_rankedResultPollActiveGen = pollGen;
					if (immediateFirst)
						g_rankedResultLastFetchMs = MonotonicNowMs();
					pollToken = ++g_rankedResultPollToken;
					ladder = ActiveRankedLadderSlugLocked();
					backoff = GetRankedResultBackoffScheduleLocked();
				}
				CancelDelayedRankedResultPolls(0u);
				uint32_t firstDelayMs = 0u;
				size_t nextRetryIdx = 0u;
				if (!immediateFirst && !backoff.empty())
				{
					firstDelayMs = backoff[0];
					nextRetryIdx = 1u;
				}
				EmitLog("[ForGlory:Ranked] result poll armed (matchId=" + matchId +
					", reason=" + std::string(reason ? reason : "unknown") +
					", gen=" + std::to_string(pollGen) +
					", delayMs=" + std::to_string(firstDelayMs) +
					", allowRetry=" + std::to_string(allowRetry ? 1 : 0) + ")");
				DispatchRankedResultAttempt(baseUrl, matchId, uid, playKey, std::move(headers), ladder,
					pollGen, pollToken, nextRetryIdx, firstDelayMs, allowRetry, 1u);
			}

			void HandleRankedReportResponseImpl(const std::string& baseUrl,
			                                    const std::string& matchId,
			                                    const std::string& uid,
			                                    const std::string& playKey,
			                                    const std::vector<std::pair<std::string, std::string>>& getHeaders,
			                                    const smash4_online::HttpPostResponse& resp,
			                                    uint64_t expectedPollGen,
			                                    bool isLeaveReport,
			                                    bool isPingDeclined)
			{
				uint64_t effectiveGen = 0u;
				bool setDoneOrAborted = false;
				{
					std::lock_guard lk(g_mtx);
					if (expectedPollGen != 0u && expectedPollGen != g_rankedResultPollGen)
					{
						EmitLog("[ForGlory:Ranked] ignored stale report response (matchId=" + matchId +
							", gen=" + std::to_string(expectedPollGen) +
							", curGen=" + std::to_string(g_rankedResultPollGen) + ")");
						return;
					}
					effectiveGen = (expectedPollGen != 0u) ? expectedPollGen : g_rankedResultPollGen;
					setDoneOrAborted = g_rankedSetOver || g_rankedAbortReported || isLeaveReport;
				}

				if (!resp.transport_ok || resp.http_status < 200 || resp.http_status >= 300)
				{
					EmitLog("[ForGlory:Ranked] report HTTP failed status=" + std::to_string(resp.http_status) +
						(resp.error.empty() ? std::string{} : (" err=" + resp.error)));
					const bool transientFail = !resp.transport_ok || resp.http_status >= 500 || resp.http_status == 429;
					if (transientFail && setDoneOrAborted && !isPingDeclined)
					{
						ScheduleRankedResultPoll(baseUrl, matchId, uid, playKey, getHeaders,
							effectiveGen, /*immediateFirst=*/false, /*allowRetry=*/true,
							"report_http_transient", /*forceSupersedeSameMatch=*/false);
					}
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
					bool stillCurrent = false;
					{
						std::lock_guard lk(g_mtx);
						if (effectiveGen == g_rankedResultPollGen)
						{
							stillCurrent = true;
							g_rankedSetOver = true;
							g_rankedAbortReported = true;
							UnlinkActiveRankedSidecarLocked();
							if (status == "COMPLETE" || status == "SETTLED")
								g_rankedEndNotice = "Ranked set complete";
							else if (status == "ABANDONED")
								g_rankedEndNotice = "Ranked set ended (opponent left)";
							else
								g_rankedEndNotice = "Ranked set ended (" + status + ")";
							if (isPingDeclined)
							{
								if (g_lastPendingRankedMatchId == matchId)
									g_lastPendingRankedMatchId.clear();
							}
							else
							{
								g_lastPendingRankedMatchId = matchId;
							}
						}
					}
					if (stillCurrent && !isPingDeclined)
					{
						const bool settlesRating =
							(status == "COMPLETE" || status == "SETTLED" || status == "ABANDONED");
						ScheduleRankedResultPoll(baseUrl, matchId, uid, playKey, getHeaders,
							effectiveGen, /*immediateFirst=*/true, /*allowRetry=*/settlesRating,
							settlesRating ? "report_terminal_settled" : "report_terminal_other",
							/*forceSupersedeSameMatch=*/true);
					}
					return;
				}

				// Non-terminal status (e.g. "ASSIGNED") after local set end or leave report:
				// local player reported before opponent (or unilateral opponent_left grace is active).
				// Arm bounded backoff polling against /v1/ranked/result keyed by (matchId, pollGen).
				if ((status == "ASSIGNED" || status.empty()) && setDoneOrAborted && !isPingDeclined)
				{
					bool stillCurrent = false;
					{
						std::lock_guard lk(g_mtx);
						if (effectiveGen == g_rankedResultPollGen)
						{
							stillCurrent = true;
							g_lastPendingRankedMatchId = matchId;
							if (g_rankedRankInfo.state == 0u)
								g_rankedRankInfo.state = 1u;
						}
					}
					if (stillCurrent)
					{
						ScheduleRankedResultPoll(baseUrl, matchId, uid, playKey, getHeaders,
							effectiveGen, /*immediateFirst=*/false, /*allowRetry=*/true,
							isLeaveReport ? "report_leave_assigned" : "report_game_assigned",
							/*forceSupersedeSameMatch=*/true);
					}
				}
			}
		} // namespace

		void HandleRankedReportResponse(const std::string& baseUrl,
		                                const std::string& matchId,
		                                const std::string& uid,
		                                const std::string& playKey,
		                                const std::vector<std::pair<std::string, std::string>>& getHeaders,
		                                const smash4_online::HttpPostResponse& resp,
		                                uint64_t expectedPollGen,
		                                bool isLeaveReport,
		                                bool isPingDeclined)
		{
			HandleRankedReportResponseImpl(baseUrl, matchId, uid, playKey, getHeaders, resp,
				expectedPollGen, isLeaveReport, isPingDeclined);
		}

		static std::atomic<uint32_t> g_rankedReportPostRetryDelayOverrideMs{ 0u };

		static void DispatchRankedReportPostWithRetry(
			std::string baseUrl,
			std::string endpointPath,
			std::string bodyJson,
			std::vector<std::pair<std::string, std::string>> postHeaders,
			std::string matchId,
			std::string uid,
			std::string playKey,
			std::vector<std::pair<std::string, std::string>> getHeaders,
			uint64_t pollGen,
			bool isLeaveReport,
			bool isPingDeclined,
			bool isCasualReport,
			std::string logTag,
			uint32_t attemptIndex = 0u,
			uint32_t initialDelayMs = 0u)
		{
			const std::string fullUrl = baseUrl + endpointPath;
			auto onDone = [baseUrl, endpointPath, bodyJson, postHeaders, matchId, uid, playKey,
			               getHeaders, pollGen, isLeaveReport, isPingDeclined, isCasualReport,
			               logTag, attemptIndex](smash4_online::HttpPostResponse resp) mutable {
				if (g_httpStoppingFast.load(std::memory_order_acquire))
					return;
				if (ForGloryOnline::ShouldRetryTransientRankedReportPost(
				        resp.transport_ok, resp.http_status, attemptIndex))
				{
					const uint32_t overrideDelay =
						g_rankedReportPostRetryDelayOverrideMs.load(std::memory_order_acquire);
					const uint32_t delayMs = (overrideDelay > 0u)
						? overrideDelay
						: ForGloryOnline::RankedReportRetryDelayMs(attemptIndex);
					EmitLog("[ForGlory:Ranked] transient HTTP failure on POST " + endpointPath +
						" (matchId=" + matchId + " tag=" + logTag +
						" ok=" + std::to_string(resp.transport_ok ? 1 : 0) +
						" status=" + std::to_string(resp.http_status) +
						(resp.error.empty() ? std::string{} : (" err=" + resp.error)) +
						") -> retry " + std::to_string(attemptIndex + 1u) + "/" +
						std::to_string(ForGloryOnline::kRankedReportPostMaxRetries) +
						" in " + std::to_string(delayMs) + "ms");
					DispatchRankedReportPostWithRetry(
						std::move(baseUrl), std::move(endpointPath), std::move(bodyJson),
						std::move(postHeaders), std::move(matchId), std::move(uid), std::move(playKey),
						std::move(getHeaders), pollGen, isLeaveReport, isPingDeclined, isCasualReport,
						std::move(logTag), attemptIndex + 1u, delayMs);
					return;
				}
				if (isCasualReport)
				{
					if (!resp.transport_ok || resp.http_status < 200 || resp.http_status >= 300)
					{
						EmitLog("[ForGlory:Unranked] POST " + endpointPath + " failed (tag=" + logTag +
							" matchId=" + matchId +
							" status=" + std::to_string(resp.http_status) +
							(resp.error.empty() ? std::string{} : (" err=" + resp.error)) + ")");
					}
					return;
				}
				HandleRankedReportResponse(baseUrl, matchId, uid, playKey, getHeaders, resp,
					pollGen, isLeaveReport, isPingDeclined);
			};

			// Use rankedPollGen=0 so CancelDelayedRankedResultPolls(0) never cancels in-flight
			// idempotent POST retries across a brief 4glory-accounts service restart.
			EnqueueDelayedHttpRequestAsync(initialDelayMs, /*rankedPollGen=*/0u, "POST", fullUrl,
				bodyJson, postHeaders, std::move(onDone), 5000u);
		}

		void EnqueueHttpRequestAsync(std::string method,
		                             std::string url,
		                             std::string bodyJson,
		                             std::vector<std::pair<std::string, std::string>> headers,
		                             std::function<void(smash4_online::HttpPostResponse)> cb,
		                             uint32_t timeoutMs)
		{
			if (g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				return;
			std::lock_guard lk(g_httpMtx);
			if (g_httpDrainingStop)
				return;
			if (g_httpStop)
			{
				if (g_httpWorker.joinable())
					return;
				g_httpStop = false;
				g_httpStoppingFast.store(false, std::memory_order_release);
			}
			if (g_httpQueue.size() >= 32u)
			{
				g_httpQueue.pop_front();
				++g_httpQueueEvictedCount;
			}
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
			if (g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				return;
			std::lock_guard lk(g_httpMtx);
			if (g_httpDrainingStop)
				return;
			if (g_httpStop)
			{
				if (g_httpWorker.joinable())
					return;
				g_httpStop = false;
				g_httpStoppingFast.store(false, std::memory_order_release);
			}
			if (g_httpQueue.size() >= 32u)
			{
				g_httpQueue.pop_front();
				++g_httpQueueEvictedCount;
			}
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
				g_httpDrainingStop = true;
				// Immediately drop all pending delayed background polls (e.g. 60-130s ranked
				// result backoff timers) so shutdown exits promptly without sleeping.
				g_delayedHttpJobs.clear();
				++g_delayedHttpSeq;
				// Retain up to 3 short-timeout POST jobs (e.g. match-end telemetry, ranked
				// report-leave, and spectate /stop) capped at 2000 ms so closing Cemu flushes
				// cleanly without discarding shutdown control signals, while dropping background GETs.
				std::deque<PendingHttpJob> flushPosts;
				for (auto& j : g_httpQueue)
				{
					if (j.method == "POST" && j.timeoutMs <= 2500u && flushPosts.size() < 3u)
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
			g_httpDrainingStop = false;
			g_httpStoppingFast.store(false, std::memory_order_release);
		}

		void CancelDelayedRankedResultPolls(uint64_t onlyGen) noexcept
		{
			std::lock_guard lk(g_httpMtx);
			const size_t before = g_delayedHttpJobs.size();
			g_delayedHttpJobs.erase(
				std::remove_if(g_delayedHttpJobs.begin(), g_delayedHttpJobs.end(),
					[onlyGen](const DelayedHttpJob& dj) {
						if (onlyGen == 0u)
							return dj.rankedPollGen != 0u;
						return dj.rankedPollGen == onlyGen;
					}),
				g_delayedHttpJobs.end());
			if (g_delayedHttpJobs.size() != before)
			{
				++g_delayedHttpSeq;
				g_httpCv.notify_one();
			}
		}

		void SetRankedResultBackoffScheduleForTest(std::vector<uint32_t> delaysMs)
		{
			std::lock_guard lk(g_mtx);
			g_rankedResultBackoffOverrideMs = std::move(delaysMs);
		}

		void ResetRankedResultBackoffScheduleForTest()
		{
			std::lock_guard lk(g_mtx);
			g_rankedResultBackoffOverrideMs.clear();
		}

		void SetRankedReportPostRetryDelayForTest(uint32_t delayMs) noexcept
		{
			g_rankedReportPostRetryDelayOverrideMs.store(delayMs, std::memory_order_release);
		}

		void ResetRankedReportPostRetryDelayForTest() noexcept
		{
			g_rankedReportPostRetryDelayOverrideMs.store(0u, std::memory_order_release);
		}

		bool IsHttpWorkerJoinableForTest() noexcept
		{
			std::lock_guard lk(g_httpMtx);
			return g_httpWorker.joinable();
		}

		size_t GetHttpQueueSizeForTest() noexcept
		{
			std::lock_guard lk(g_httpMtx);
			return g_httpQueue.size();
		}

		size_t GetDelayedHttpQueueSizeForTest() noexcept
		{
			std::lock_guard lk(g_httpMtx);
			return g_delayedHttpJobs.size();
		}

		uint64_t GetHttpQueueEvictedCountForTest() noexcept
		{
			std::lock_guard lk(g_httpMtx);
			return g_httpQueueEvictedCount;
		}

		void ResetHttpQueueEvictedCountForTest() noexcept
		{
			std::lock_guard lk(g_httpMtx);
			g_httpQueueEvictedCount = 0ull;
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
			UnlinkActiveRankedSidecarLocked();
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

		// Replay recorder globals are defined in CoreBackendReplay.cpp (extern in CoreBackendInternal.h).

		std::string SpectateUrlEncodeQuery(std::string_view raw)
		{
			return UrlEncodeQuery(raw);
		}

		std::string ResolveSpectateApiBaseUrlLocked()
		{
			return ResolveRankedApiBaseUrlLocked();
		}

		std::vector<std::pair<std::string, std::string>> BuildSpectateAuthHeadersLocked(bool isPost)
		{
			return BuildRankedHeadersLocked(isPost);
		}

		void RebuildStageStepLocked()
		{
			if (!g_stage.active)
				return;
			const bool bayoActive = (g_stage.bayoClausePickerSide == 0 || g_stage.bayoClausePickerSide == 1) &&
			                        !g_stage.teamsPlan.valid && !g_stage.anyonePicks && !g_stage.freePickAllStages;
			if (bayoActive)
			{
				g_stage.stepIdx = 0u;
				g_stage.stepRemaining = 1u;
				g_stage.currentActor = g_stage.bayoClausePickerSide;
				g_stage.struck.clear();
				return;
			}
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
					if (ForGloryOnline::Hygiene::ShouldAutoDecideSingleStarterGame1(
					        bayoActive,
					        g_stage.anyonePicks,
					        g_stage.freePickAllStages,
					        g_stage.game,
					        g_stage.starters.size(),
					        g_stage.strikePattern.size()))
					{
						g_stage.decidedStage = g_stage.starters[0];
					}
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
			const bool bayoActive = (g_stage.bayoClausePickerSide == 0 || g_stage.bayoClausePickerSide == 1) &&
			                        !g_stage.teamsPlan.valid && !g_stage.anyonePicks && !g_stage.freePickAllStages;
			v.bayoClauseActive = bayoActive;
			v.omegaStages = g_stage.omegaStages;
			v.linkedStages = g_stage.linkedStages;
			v.dsrMode = static_cast<uint8_t>(g_stage.dsrMode);
			v.struck = g_stage.struck;
			v.decidedStage = g_stage.decidedStage;
			if (bayoActive)
			{
				auto appendUnique = [&](uint8_t sid) {
					if (std::find(v.page.begin(), v.page.end(), sid) == v.page.end())
						v.page.push_back(sid);
				};
				for (uint8_t s : g_stage.starters)
					appendUnique(s);
				for (uint8_t c : g_stage.counterpicks)
					appendUnique(c);
				for (uint8_t om : g_stage.omegaStages)
					appendUnique(om);
			}
			else
			{
				v.page = (g_stage.game == 1u) ? g_stage.starters : g_stage.counterpicks;
				if (g_stage.game > 1u && !g_stage.freePickAllStages)
				{
					for (uint8_t om : g_stage.omegaStages)
					{
						if (std::find(v.page.begin(), v.page.end(), om) == v.page.end())
							v.page.push_back(om);
					}
				}
			}
			if (!bayoActive && (g_stage.stepIdx > 0u || g_stage.bans == 0u))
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
				constexpr int64_t kPickTimerGraceSeconds = 3;
				const auto nowSteady = std::chrono::steady_clock::now();
				const int64_t elapsedSec = (g_stage.stepStartSteady.time_since_epoch().count() != 0)
					? std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(nowSteady - g_stage.stepStartSteady).count())
					: 0;
				const int64_t remSec = static_cast<int64_t>(g_stage.stepTimeoutSeconds) - elapsedSec;
				v.seconds = static_cast<uint8_t>(std::clamp<int64_t>(remSec, 0, 255));
				v.timeUp = (remSec <= -kPickTimerGraceSeconds);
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
			if (bayoActive)
			{
				v.type = BrawlOnlineCore::StageStepType::Pick;
				v.isStriking = false;
			}
			else if (g_stage.game == 1u && !g_stage.anyonePicks && !g_stage.strikePattern.empty())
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
			g_stage.bayoClausePickerSide = -1;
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
					{
						g_rankedSetOver = true;
						g_lastPendingRankedMatchId = g_rankedMatchId;
					}
				}
			}
			RebuildStageStepLocked();
			g_stage.stepStartSteady = std::chrono::steady_clock::now();
		}

		void ResetFeatureStateLocked()
		{
			ResetSpectateStateLocked();
			g_replayRecorder.reset();
			g_replayRecording = false;
			g_stage = {};
			g_rankedSetOver = false;
			g_rankedEndNotice.clear();
			g_rankedMatchId.clear();
			g_lastPendingRankedMatchId.clear();
			++g_rankedResultPollGen;
			++g_rankedResultPollToken;
			g_rankedResultSettledThisGen = false;
			g_rankedResultPollActive = false;
			g_rankedResultPollMatchId.clear();
			g_rankedResultPollActiveGen = 0u;
			g_rankedResultLastFetchMs = 0u;
			g_rankedProfileRefreshInFlightGen = 0u;
			g_rankedProfileLastFetchMs = 0u;
			g_rankedResultBackoffOverrideMs.clear();
			g_rankedLocalSlot = 0;
			g_rankedEnteredStageSelect = false;
			g_rankedGame1Live = false;
			g_rankedGame1LiveAtomic.store(false, std::memory_order_release);
			g_rankedGamesCompleted = 0u;
			g_rankedStartedAtMs = 0u;
			g_rankedAbortReported = false;
			g_rankedRankInfo = {};
			g_rankedLocalBo3.Reset();
			UnlinkActiveRankedSidecarLocked();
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
				!Detail::g_room.ruleset.hasExplicitStageExtras &&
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
			{
				const uint8_t s8 = static_cast<uint8_t>(s & 0xFFu);
				if (std::find(Detail::g_stage.starters.begin(), Detail::g_stage.starters.end(), s8) ==
				    Detail::g_stage.starters.end())
				{
					Detail::g_stage.starters.push_back(s8);
				}
			}
		}
		if (!starters.empty() || !counterpicks.empty())
		{
			Detail::g_stage.counterpicks = ForGloryOnline::Hygiene::BuildStageSetupCounterpickPool(
				Detail::g_stage.starters,
				counterpicks,
				Detail::g_stage.omegaStages,
				freePickAllStages);
		}
		else if (!freePickAllStages)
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

	void StageSetupSetBayoClause(int pickerSide)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_stage.active || Detail::g_stage.decidedStage != 0xFFFFu)
			return;
		if (!Detail::g_stage.actions.empty() || !Detail::g_stage.struck.empty())
			return;
		const int norm = (pickerSide == 0 || pickerSide == 1) ? pickerSide : -1;
		Detail::g_stage.bayoClausePickerSide = norm;
		Detail::RebuildStageStepLocked();
		Detail::g_stage.stepStartSteady = std::chrono::steady_clock::now();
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
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_rankedMatchId = ResolveCanonicalRankedMatchId(
				handover.matchId,
				Detail::g_hasStoredAssignment,
				Detail::g_storedAssignment.match_id,
				Detail::g_storedAssignment.canonical_match_id);
			// Do NOT promote g_lastPendingRankedMatchId until this set actually ends or aborts;
			// otherwise mid-Bo3 CSS pass-throughs would prematurely poll /v1/ranked/result.
			Detail::g_lastPendingRankedMatchId.clear();
			++Detail::g_rankedResultPollGen;
			++Detail::g_rankedResultPollToken;
			Detail::g_rankedResultSettledThisGen = false;
			Detail::g_rankedResultPollActive = false;
			Detail::g_rankedResultPollMatchId.clear();
			Detail::g_rankedResultPollActiveGen = 0u;
			Detail::g_rankedResultLastFetchMs = 0u;
			Detail::g_rankedProfileRefreshInFlightGen = 0u;
			Detail::g_rankedProfileLastFetchMs = 0u;
			// Clear stale ELO delta from any prior set while preserving the last known rating.
			Detail::g_rankedRankInfo.hasChange = false;
			Detail::g_rankedRankInfo.change = 0.0f;
			Detail::ParseUserJsonFileLocked(false);
			Detail::g_rankedLocalSlot = std::clamp(handover.localSlot, 0, 7);
			Detail::g_rankedEnteredStageSelect = false;
			Detail::g_rankedGame1Live = false;
			Detail::g_rankedGame1LiveAtomic.store(false, std::memory_order_release);
			Detail::g_rankedGamesCompleted = 0u;
			Detail::g_rankedStartedAtMs = Detail::UnixNowMs();
			Detail::g_rankedAbortReported = false;
			Detail::g_rankedSetOver = false;
			Detail::g_rankedEndNotice.clear();
			Detail::g_rankedLocalBo3.Reset();
			Detail::WriteActiveRankedSidecarLocked();
			Detail::WriteGameStatusLocked(true);
		}
		Detail::CancelDelayedRankedResultPolls(0u);
	}

	void RankedOnStageSelect()
	{
		std::lock_guard lk(Detail::g_mtx);
		const bool changed = !Detail::g_rankedEnteredStageSelect;
		Detail::g_rankedEnteredStageSelect = true;
		if (changed && Detail::HasActiveUnfinishedRankedSetLocked())
		{
			Detail::WriteActiveRankedSidecarLocked();
			Detail::WriteGameStatusLocked(true);
		}
	}

	void RankedOnLiveSimFrame(uint64_t simFrame)
	{
		if (simFrame < kRankedGame1LiveSimFrames ||
		    Detail::g_rankedGame1LiveAtomic.load(std::memory_order_acquire))
		{
			return;
		}
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::HasActiveUnfinishedRankedSetLocked() || Detail::g_rankedGame1Live)
			return;
		Detail::g_rankedGame1Live = true;
		Detail::g_rankedEnteredStageSelect = true;
		Detail::g_rankedGame1LiveAtomic.store(true, std::memory_order_release);
		Detail::WriteActiveRankedSidecarLocked();
		Detail::WriteGameStatusLocked(true);
	}

	void RankedOnGameResult(const BrawlOnlineCore::ReportedGameResult& res)
	{
		std::string baseUrl;
		std::string matchId;
		std::string uid;
		std::string playKey;
		int localSlot = 0;
		uint64_t pollGen = 0u;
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
			pollGen = Detail::g_rankedResultPollGen;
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
				const bool decided = Detail::g_rankedLocalBo3.RecordNormalWinAndCheckDecided(
					std::max<uint32_t>(1u, res.game), bo3WinnerSide);
				Detail::g_rankedGamesCompleted =
					static_cast<uint32_t>(Detail::g_rankedLocalBo3.wins[0] + Detail::g_rankedLocalBo3.wins[1]);
				Detail::g_rankedGame1Live = true;
				Detail::g_rankedEnteredStageSelect = true;
				Detail::g_rankedGame1LiveAtomic.store(true, std::memory_order_release);
				if (decided)
				{
					Detail::g_rankedSetOver = true;
					Detail::g_lastPendingRankedMatchId = matchId;
					locallyDecidedNow = true;
					Detail::UnlinkActiveRankedSidecarLocked();
				}
				else
				{
					Detail::WriteActiveRankedSidecarLocked();
				}
				Detail::WriteGameStatusLocked(true);
			}
			else if ((res.end == 3u || (res.end == 1u && res.quitter == static_cast<uint8_t>(localSlot))) && !matchId.empty())
			{
				Detail::g_rankedAbortReported = true;
				Detail::g_lastPendingRankedMatchId = matchId;
				Detail::UnlinkActiveRankedSidecarLocked();
			}
		}
		Detail::FlushPendingRankedPollCancelUnlocked();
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
			Detail::DispatchRankedReportPostWithRetry(
				baseUrl, "/v1/ranked/report-leave", picojson::value(o).serialize(), std::move(postHeaders),
				matchId, uid, playKey, getHeaders, pollGen,
				/*isLeaveReport=*/true, /*isPingDeclined=*/false, /*isCasualReport=*/false,
				res.end == 3u ? "desync" : "local_quit");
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
		Detail::DispatchRankedReportPostWithRetry(
			baseUrl, "/v1/ranked/report-game", picojson::value(o).serialize(), std::move(postHeaders),
			matchId, uid, playKey, getHeaders, pollGen,
			/*isLeaveReport=*/false, /*isPingDeclined=*/false, /*isCasualReport=*/false,
			"game_" + std::to_string(std::max<uint32_t>(1u, res.game)));
	}

	void SetPublicCasualReportSinkForTest(PublicCasualReportTestSinkFn sink)
	{
		std::lock_guard lk(Detail::g_publicCasualReportTestSinkMtx);
		Detail::g_publicCasualReportTestSink = std::move(sink);
	}

	std::string BuildPublicCasualReportGameJson(
		const BrawlOnlineCore::MatchHandover& handover,
		const BrawlOnlineCore::ReportedGameResult& res,
		std::string_view canonicalMatchId,
		std::string_view localUid,
		std::string_view playKey)
	{
		const bool isUnranked = (handover.mode == BrawlOnlineCore::SearchMode::Unranked);
		const bool isTwos = (handover.mode == BrawlOnlineCore::SearchMode::Twos);
		if (!isUnranked && !isTwos)
			return {};
		if (res.end != 0u || res.cancelled)
			return {};
		const uint32_t gameIndex = (res.game == 0u) ? 1u : res.game;
		if (gameIndex == 0u || gameIndex > kMaxCasualReportGameIndex)
			return {};
		const std::string matchId = Detail::TrimAscii(canonicalMatchId);
		if (matchId.empty() || matchId.size() > 128u)
			return {};
		const int localSlot = handover.localSlot;
		if (localSlot < 0 || localSlot >= 4)
			return {};

		const std::string uidStr = Detail::TrimAscii(localUid);
		const std::string playKeyStr = Detail::TrimAscii(playKey);

		bool localWon = false;
		bool opponentWon = false;
		if (isTwos)
		{
			const bool localPresent = (res.presentMask & static_cast<uint8_t>(1u << localSlot)) != 0u;
			const bool winnerPresent = (res.winner < 4u) &&
				((res.presentMask & static_cast<uint8_t>(1u << res.winner)) != 0u);
			if (!localPresent || !winnerPresent)
				return {};
			localWon = (res.team[res.winner] == res.team[static_cast<size_t>(localSlot)]);
			opponentWon = !localWon;
		}
		else
		{
			if (localSlot >= 2 || res.winner >= 2u)
				return {};
			if (res.presentMask != 0u &&
			    (res.presentMask & static_cast<uint8_t>(1u << res.winner)) == 0u)
			{
				return {};
			}
			localWon = (res.winner == static_cast<uint8_t>(localSlot));
			opponentWon = !localWon;
		}

		picojson::object o;
		if (!uidStr.empty())
			o["uid"] = picojson::value(uidStr);
		if (!playKeyStr.empty())
			o["playKey"] = picojson::value(playKeyStr);
		o["matchId"] = picojson::value(matchId);
		o["gameIndex"] = picojson::value(static_cast<double>(gameIndex));
		if (localWon)
		{
			if (IsValidUuid36(uidStr))
				o["winner"] = picojson::value(uidStr);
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

		// For 2v2 Doubles, include explicit ReportedTwosPlayer entries (uid, team, left, eliminated)
		// whenever all 4 seats have valid distinct UUIDs and a balanced 2v2 team split (0/1).
		// Otherwise omit "players" so accounts resolves seats cleanly from mm_matches.teams/pairs.
		if (isTwos)
		{
			std::array<std::string, 4> seatUids{};
			std::array<uint8_t, 4> seatTeams{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
			for (const auto& hp : handover.players)
			{
				if (hp.slot < 0 || hp.slot >= 4)
					continue;
				const size_t idx = static_cast<size_t>(hp.slot);
				const std::string pUid = Detail::TrimAscii(hp.uid);
				if (IsValidUuid36(pUid))
					seatUids[idx] = pUid;
				if (hp.team <= 1u)
					seatTeams[idx] = hp.team;
			}
			if (seatUids[static_cast<size_t>(localSlot)].empty() && IsValidUuid36(uidStr))
				seatUids[static_cast<size_t>(localSlot)] = uidStr;
			for (int s = 0; s < 4; ++s)
			{
				if ((res.presentMask & static_cast<uint8_t>(1u << s)) != 0u &&
				    res.team[static_cast<size_t>(s)] <= 1u)
				{
					seatTeams[static_cast<size_t>(s)] = res.team[static_cast<size_t>(s)];
				}
			}
			bool allSeatsValid = true;
			int team0Count = 0;
			int team1Count = 0;
			for (int s = 0; s < 4; ++s)
			{
				const size_t idx = static_cast<size_t>(s);
				if (!IsValidUuid36(seatUids[idx]) || seatTeams[idx] > 1u)
				{
					allSeatsValid = false;
					break;
				}
				for (int prev = 0; prev < s; ++prev)
				{
					if (seatUids[static_cast<size_t>(prev)] == seatUids[idx])
					{
						allSeatsValid = false;
						break;
					}
				}
				if (!allSeatsValid)
					break;
				if (seatTeams[idx] == 0u)
					++team0Count;
				else
					++team1Count;
			}
			if (allSeatsValid && team0Count == 2 && team1Count == 2)
			{
				picojson::array playersArr;
				for (int s = 0; s < 4; ++s)
				{
					const size_t idx = static_cast<size_t>(s);
					const bool seatLeft = (res.quitter == static_cast<uint8_t>(s)) ||
					                      ((res.presentMask & static_cast<uint8_t>(1u << s)) == 0u);
					const bool seatEliminated = seatLeft && (res.stocks[idx] <= 0);
					picojson::object po;
					po["uid"] = picojson::value(seatUids[idx]);
					po["team"] = picojson::value(static_cast<double>(seatTeams[idx]));
					po["left"] = picojson::value(seatLeft);
					po["eliminated"] = picojson::value(seatEliminated);
					playersArr.emplace_back(std::move(po));
				}
				o["players"] = picojson::value(std::move(playersArr));
			}
		}

		return picojson::value(o).serialize();
	}

	void PublicCasualOnGameResult(const BrawlOnlineCore::MatchHandover& handover,
	                              const BrawlOnlineCore::ReportedGameResult& res)
	{
		const bool isUnranked = (handover.mode == BrawlOnlineCore::SearchMode::Unranked);
		const bool isTwos = (handover.mode == BrawlOnlineCore::SearchMode::Twos);
		if (!isUnranked && !isTwos)
			return;
		if (res.end != 0u || res.cancelled)
			return;
		if (Detail::g_httpStoppingFast.load(std::memory_order_acquire))
			return;

		std::string baseUrl;
		std::string matchId;
		std::string uid;
		std::string playKey;
		std::vector<std::pair<std::string, std::string>> postHeaders;
		{
			// Strictly read-only lock: never mutate Ranked Bo3/set/sidecar/poll state.
			std::lock_guard lk(Detail::g_mtx);
			Detail::ParseUserJsonFileLocked(false);
			baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			matchId = ResolveCanonicalPublicMatchId(
				handover.matchId,
				Detail::g_hasStoredAssignment,
				Detail::g_storedAssignment.match_id,
				Detail::g_storedAssignment.canonical_match_id,
				Detail::g_storedAssignment.session_seed);
			uid = Detail::g_userIdentity.uid_str;
			playKey = Detail::g_userIdentity.play_key;
			postHeaders = Detail::BuildRankedHeadersLocked(true);
		}

		const std::string modeTag = isTwos ? "twos" : "unranked";
		if (baseUrl.empty() || matchId.empty())
		{
			Detail::EmitLog("[ForGlory:Unranked] PublicCasualOnGameResult skipped (mode=" + modeTag +
				" baseUrlEmpty=" + std::to_string(baseUrl.empty() ? 1 : 0) +
				" matchIdEmpty=" + std::to_string(matchId.empty() ? 1 : 0) + ")");
			return;
		}

		const std::string bodyJson = BuildPublicCasualReportGameJson(handover, res, matchId, uid, playKey);
		if (bodyJson.empty())
		{
			Detail::EmitLog("[ForGlory:Unranked] PublicCasualOnGameResult skipped (mode=" + modeTag +
				" matchId=" + matchId + " game=" + std::to_string(std::max<uint32_t>(1u, res.game)) +
				" winner=" + std::to_string(res.winner) + ")");
			return;
		}

		const std::string url = baseUrl + "/v1/ranked/report-game";
		const uint32_t gameIdx = std::max<uint32_t>(1u, res.game);

		PublicCasualReportTestSinkFn testSink;
		{
			std::lock_guard lk(Detail::g_publicCasualReportTestSinkMtx);
			testSink = Detail::g_publicCasualReportTestSink;
		}
		if (testSink)
		{
			testSink(url, bodyJson, postHeaders);
			return;
		}

		Detail::EmitLog("[ForGlory:Unranked] POST " + url + " (mode=" + modeTag +
			" matchId=" + matchId + " game=" + std::to_string(gameIdx) +
			" winner=" + std::to_string(res.winner) + ")");
		Detail::DispatchRankedReportPostWithRetry(
			baseUrl, "/v1/ranked/report-game", bodyJson, std::move(postHeaders),
			matchId, uid, playKey, {}, /*pollGen=*/0u,
			/*isLeaveReport=*/false, /*isPingDeclined=*/false, /*isCasualReport=*/true,
			modeTag + "_g" + std::to_string(gameIdx));
	}

	void RankedOnPeerGone(bool early)
	{
		std::string baseUrl;
		std::string matchId;
		std::string uid;
		std::string playKey;
		bool beforeSss = true;
		uint64_t pollGen = 0u;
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
			pollGen = Detail::g_rankedResultPollGen;
			beforeSss = !Detail::g_rankedEnteredStageSelect;
			alreadyHandled = Detail::g_rankedSetOver || Detail::g_rankedAbortReported;
			if (!alreadyHandled && !matchId.empty())
			{
				Detail::g_rankedSetOver = true;
				Detail::g_rankedAbortReported = true;
				Detail::g_lastPendingRankedMatchId = matchId;
				Detail::UnlinkActiveRankedSidecarLocked();
			}
			postHeaders = Detail::BuildRankedHeadersLocked(true);
			getHeaders = Detail::BuildRankedHeadersLocked(false);
		}
		Detail::FlushPendingRankedPollCancelUnlocked();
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
		Detail::DispatchRankedReportPostWithRetry(
			baseUrl, "/v1/ranked/report-leave", picojson::value(o).serialize(), std::move(postHeaders),
			matchId, uid, playKey, getHeaders, pollGen,
			/*isLeaveReport=*/true, /*isPingDeclined=*/false, /*isCasualReport=*/false,
			"opponent_left");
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
			if (!Detail::g_rankedMatchId.empty())
				Detail::g_lastPendingRankedMatchId = Detail::g_rankedMatchId;
			Detail::UnlinkActiveRankedSidecarLocked();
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
		uint64_t pollGen = 0u;
		std::vector<std::pair<std::string, std::string>> postHeaders;
		std::vector<std::pair<std::string, std::string>> getHeaders;
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::ParseUserJsonFileLocked(false);
			baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
			matchId = Detail::g_rankedMatchId;
			uid = Detail::g_userIdentity.uid_str;
			playKey = Detail::g_userIdentity.play_key;
			pollGen = Detail::g_rankedResultPollGen;
			postHeaders = Detail::BuildRankedHeadersLocked(true);
			getHeaders = Detail::BuildRankedHeadersLocked(false);
			// High-ping decline cleanly cancels before match start; never allow window-close
			// shutdown to emit a penalized kind="left" report-leave afterwards.
			if (!matchId.empty())
			{
				Detail::g_rankedAbortReported = true;
				Detail::g_rankedSetOver = true;
				if (Detail::g_lastPendingRankedMatchId == matchId)
					Detail::g_lastPendingRankedMatchId.clear();
				Detail::UnlinkActiveRankedSidecarLocked();
			}
		}
		Detail::FlushPendingRankedPollCancelUnlocked();
		if (baseUrl.empty() || matchId.empty())
			return;
		picojson::object o;
		if (!uid.empty()) o["uid"] = picojson::value(uid);
		if (!playKey.empty()) o["playKey"] = picojson::value(playKey);
		o["matchId"] = picojson::value(matchId);
		o["kind"] = picojson::value("ping_declined");
		o["beforeStageSelect"] = picojson::value(true);
		o["cause"] = picojson::value("ping_declined");
		Detail::DispatchRankedReportPostWithRetry(
			baseUrl, "/v1/ranked/report-leave", picojson::value(o).serialize(), std::move(postHeaders),
			matchId, uid, playKey, getHeaders, pollGen,
			/*isLeaveReport=*/true, /*isPingDeclined=*/true, /*isCasualReport=*/false,
			"ping_declined");
	}

	void RankedOnSearch()
	{
		std::string baseUrl;
		std::string pendingMatchId;
		std::string uid;
		std::string playKey;
		std::string ladder;
		uint64_t pollGen = 0u;
		bool activeSetInProgress = false;
		bool shouldPollResultNow = false;
		bool needProfileFallback = false;
		std::vector<std::pair<std::string, std::string>> getHeaders;
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::ParseUserJsonFileLocked(true);
			activeSetInProgress =
				!Detail::g_rankedMatchId.empty() &&
				!Detail::g_rankedSetOver &&
				!Detail::g_rankedAbortReported;
			if (!activeSetInProgress)
			{
				baseUrl = Detail::ResolveRankedApiBaseUrlLocked();
				pendingMatchId = Detail::g_lastPendingRankedMatchId;
				uid = Detail::g_userIdentity.uid_str;
				playKey = Detail::g_userIdentity.play_key;
				ladder = Detail::ActiveRankedLadderSlugLocked();
				pollGen = Detail::g_rankedResultPollGen;
				getHeaders = Detail::BuildRankedHeadersLocked(false);
				if (!baseUrl.empty() && !uid.empty())
				{
					if (!pendingMatchId.empty() && !Detail::g_rankedResultSettledThisGen)
					{
						if (Detail::g_rankedRankInfo.state == 0u)
							Detail::g_rankedRankInfo.state = 1u;
						const uint64_t nowMs = Detail::MonotonicNowMs();
						const bool recentlyFetched =
							Detail::g_rankedResultPollActive &&
							Detail::g_rankedResultPollMatchId == pendingMatchId &&
							Detail::g_rankedResultPollActiveGen == pollGen &&
							Detail::g_rankedResultLastFetchMs != 0u &&
							nowMs >= Detail::g_rankedResultLastFetchMs &&
							(nowMs - Detail::g_rankedResultLastFetchMs) < 1000u;
						shouldPollResultNow = !recentlyFetched;
						needProfileFallback = (Detail::g_rankedRankInfo.state != 2u);
					}
					else if (!Detail::g_rankedResultSettledThisGen)
					{
						if (Detail::g_rankedRankInfo.state == 0u)
							Detail::g_rankedRankInfo.state = 1u;
						needProfileFallback = true;
					}
				}
			}
		}
		Detail::FlushPendingRankedPollCancelUnlocked();
		if (activeSetInProgress)
			return;
		if (shouldPollResultNow)
		{
			Detail::ScheduleRankedResultPoll(baseUrl, pendingMatchId, uid, playKey, getHeaders,
				pollGen, /*immediateFirst=*/true, /*allowRetry=*/true,
				"ranked_on_search", /*forceSupersedeSameMatch=*/true);
		}
		if (needProfileFallback)
		{
			Detail::ScheduleRankedProfileRefresh(baseUrl, uid, ladder, pollGen, std::move(getHeaders), /*force=*/false);
		}
	}

	void RankedOnCleanup()
	{
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_rankedSetOver = false;
			Detail::g_rankedEndNotice.clear();
			Detail::g_rankedMatchId.clear();
			Detail::g_lastPendingRankedMatchId.clear();
			++Detail::g_rankedResultPollGen;
			++Detail::g_rankedResultPollToken;
			Detail::g_rankedResultSettledThisGen = false;
			Detail::g_rankedResultPollActive = false;
			Detail::g_rankedResultPollMatchId.clear();
			Detail::g_rankedResultPollActiveGen = 0u;
			Detail::g_rankedResultLastFetchMs = 0u;
			Detail::g_rankedProfileRefreshInFlightGen = 0u;
			Detail::g_rankedProfileLastFetchMs = 0u;
			Detail::g_rankedEnteredStageSelect = false;
			Detail::g_rankedGame1Live = false;
			Detail::g_rankedGame1LiveAtomic.store(false, std::memory_order_release);
			Detail::g_rankedGamesCompleted = 0u;
			Detail::g_rankedStartedAtMs = 0u;
			Detail::g_rankedAbortReported = false;
			Detail::g_rankedRankInfo.hasChange = false;
			Detail::g_rankedRankInfo.change = 0.0f;
			Detail::UnlinkActiveRankedSidecarLocked();
		}
		Detail::CancelDelayedRankedResultPolls(0u);
	}

	bool RankedIsSetOver()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_rankedSetOver;
	}

	bool RankedHasUnfinishedSet()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::HasActiveUnfinishedRankedSetLocked();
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
		if (chat.TickPostSetGrace())
			return false;
		if (chat.HasActiveGroup())
		{
			auto collectDisabledNotices = []() {
				std::vector<std::string> notices;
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
				return notices;
			};

			const auto res = chat.Send(text);
			if (res == ForGloryOnline::ChatClient::SendResult::Sent)
			{
				// Append grey "<Opponent> has chat disabled" notice if any connected peer signaled chat disabled.
				for (const auto& n : collectDisabledNotices())
					chat.AddNotice(n);
				return true;
			}
			if (res == ForGloryOnline::ChatClient::SendResult::NoReaders)
			{
				const auto notices = collectDisabledNotices();
				if (!notices.empty())
				{
					for (const auto& n : notices)
						chat.AddNotice(n);
				}
				else
				{
					chat.AddNotice("Nobody can read chat yet.");
				}
			}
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

	void ChatSetLocalTyping(bool active)
	{
		if (Detail::g_localChatDisabled.load(std::memory_order_acquire))
			return;
		auto& chat = ForGloryOnline::GlobalChatClient();
		if (chat.TickPostSetGrace())
			return;
		chat.SetLocalTyping(active);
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
		chat.TickPostSetGrace();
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
		if (chat.TickPostSetGrace())
			return;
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

	bool ChatBeginPostSetGrace(const std::string& matchId, uint32_t graceSec)
	{
		return ForGloryOnline::GlobalChatClient().BeginPostSetGrace(
			matchId, std::chrono::seconds(graceSec));
	}

	bool ChatIsMatchGroupActive(const std::string& matchId)
	{
		auto& chat = ForGloryOnline::GlobalChatClient();
		chat.TickPostSetGrace();
		return chat.HasActiveMatchGroup(matchId);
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

	namespace
	{
		constexpr uint64_t kQuickChatOpenMs = 3500u;
		constexpr size_t kQuickChatSlots = 16u;
		constexpr size_t kQuickChatMaxBytes = 300u;

		struct QuickChatRuntimeState
		{
			bool open = false;
			int group = 0;
			uint64_t sinceMs = 0u;
			uint64_t lastPressMs = 0u;
			uint16_t prevDpadMask = 0u;
			uint16_t prevCancelMask = 0u;
			std::string pendingSend;
			std::filesystem::path loadedPath;
			bool loadedFromFile = false;
			std::filesystem::file_time_type loadedMtime{};
			uint64_t lastDiskCheckMs = 0u;
		};

		QuickChatRuntimeState g_qcState{};

		uint64_t QuickChatNowMs() noexcept
		{
			using namespace std::chrono;
			return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
		}

		std::vector<std::string> DefaultQuickChatPhrases()
		{
			// Matches app/src/common/quick_chat.ts DEFAULT_QUICK_CHAT 1:1 (group = up/right/down/left, dir = up/right/down/left).
			return {
				"ggs", "brb", "good luck", "one more",
				"sorry", "lol", "nerf jigglypuff", "my b",
				"gotta go", "let's play again later", "bad connection", "one sec",
				"well played", "thanks", "too good", "that was fun",
			};
		}

		std::string SanitizeQuickChatPhrase(std::string_view raw)
		{
			std::string out;
			out.reserve(std::min<size_t>(raw.size(), kQuickChatMaxBytes));
			for (unsigned char c : raw)
			{
				if (c < 0x20u || c == 0x7Fu)
					continue;
				if (out.size() >= kQuickChatMaxBytes)
					break;
				out.push_back(static_cast<char>(c));
			}
			// Trim leading/trailing ASCII spaces.
			while (!out.empty() && out.front() == ' ')
				out.erase(out.begin());
			while (!out.empty() && out.back() == ' ')
				out.pop_back();
			return out;
		}

		bool QuickChatDisabledByEnv() noexcept
		{
			if (const char* envDis = std::getenv("FORGLORY_DISABLE_CHAT"); envDis && envDis[0])
				return std::strcmp(envDis, "1") == 0 || std::strcmp(envDis, "true") == 0 || std::strcmp(envDis, "yes") == 0;
			return false;
		}

		// Loads quick-chat.json from Detail::g_onlineDir when present (and hot-reloads when modified).
		// Must be called with Detail::g_mtx held.
		void QuickChatEnsureLoadedLocked(bool forceDiskCheck)
		{
			const uint64_t nowMs = QuickChatNowMs();
			const std::filesystem::path target = Detail::g_onlineDir.empty()
				? std::filesystem::path{}
				: (Detail::g_onlineDir / "quick-chat.json");

			if (!target.empty() && (forceDiskCheck || g_qcState.loadedPath != target || (nowMs - g_qcState.lastDiskCheckMs) >= 500u))
			{
				g_qcState.lastDiskCheckMs = nowMs;
				std::error_code ec;
				const bool exists = std::filesystem::is_regular_file(target, ec) && !ec;
				if (exists)
				{
					const auto mtime = std::filesystem::last_write_time(target, ec);
					if (!ec && (!g_qcState.loadedFromFile || g_qcState.loadedPath != target || g_qcState.loadedMtime != mtime || Detail::g_qcPhrases.size() != kQuickChatSlots))
					{
						std::ifstream ifs(target, std::ios::binary);
						if (ifs.is_open())
						{
							std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
							picojson::value parsed;
							const std::string err = picojson::parse(parsed, raw);
							const picojson::array* arrPtr = nullptr;
							if (err.empty())
							{
								if (parsed.is<picojson::array>())
								{
									arrPtr = &parsed.get<picojson::array>();
								}
								else if (parsed.is<picojson::object>())
								{
									const auto& obj = parsed.get<picojson::object>();
									if (auto it = obj.find("messages"); it != obj.end() && it->second.is<picojson::array>())
										arrPtr = &it->second.get<picojson::array>();
								}
							}
							if (arrPtr != nullptr)
							{
								const auto& arr = *arrPtr;
								std::vector<std::string> next(kQuickChatSlots);
								for (size_t i = 0; i < kQuickChatSlots && i < arr.size(); ++i)
								{
									if (arr[i].is<std::string>())
										next[i] = SanitizeQuickChatPhrase(arr[i].get<std::string>());
								}
								Detail::g_qcPhrases = std::move(next);
								g_qcState.loadedPath = target;
								g_qcState.loadedMtime = mtime;
								g_qcState.loadedFromFile = true;
								return;
							}
						}
					}
					if (g_qcState.loadedFromFile && Detail::g_qcPhrases.size() == kQuickChatSlots)
						return;
				}
				else if (g_qcState.loadedFromFile)
				{
					// File removed: restore defaults cleanly.
					g_qcState.loadedFromFile = false;
					g_qcState.loadedPath.clear();
					Detail::g_qcPhrases = DefaultQuickChatPhrases();
					return;
				}
			}

			if (Detail::g_qcPhrases.size() != kQuickChatSlots)
				Detail::g_qcPhrases = DefaultQuickChatPhrases();
		}

		bool QuickChatGroupHasAnyLocked(int group)
		{
			if (group < 0 || group >= 4 || Detail::g_qcPhrases.size() < kQuickChatSlots)
				return false;
			const size_t base = static_cast<size_t>(group) * 4u;
			for (size_t i = 0; i < 4u; ++i)
			{
				if (!Detail::g_qcPhrases[base + i].empty())
					return true;
			}
			return false;
		}
	} // namespace

	void QuickChatSetOnCss(bool onCss)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_qcOnCss = onCss;
		if (onCss)
		{
			QuickChatEnsureLoadedLocked(true);
		}
		else
		{
			g_qcState.open = false;
			g_qcState.prevDpadMask = 0u;
			g_qcState.prevCancelMask = 0u;
		}
	}

	void QuickChatSetDefaultPhrasesIfEmpty()
	{
		std::lock_guard lk(Detail::g_mtx);
		QuickChatEnsureLoadedLocked(true);
	}

	void QuickChatFilterPad(int /*chan*/, uint16_t* gcButtons)
	{
		if (!gcButtons)
			return;
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_qcOnCss || QuickChatDisabledByEnv())
		{
			g_qcState.open = false;
			g_qcState.prevDpadMask = 0u;
			g_qcState.prevCancelMask = 0u;
			return;
		}
		QuickChatEnsureLoadedLocked(false);

		const uint64_t nowMs = QuickChatNowMs();
		if (g_qcState.open && (nowMs - g_qcState.lastPressMs) >= kQuickChatOpenMs)
			g_qcState.open = false;

		const uint16_t curDpad = static_cast<uint16_t>(*gcButtons & 0x000Fu);
		const uint16_t curCancel = static_cast<uint16_t>(*gcButtons & 0x0200u);
		const uint16_t risingDpad = static_cast<uint16_t>(curDpad & ~g_qcState.prevDpadMask);
		const uint16_t risingCancel = static_cast<uint16_t>(curCancel & ~g_qcState.prevCancelMask);
		g_qcState.prevDpadMask = curDpad;
		g_qcState.prevCancelMask = curCancel;

		if (g_qcState.open && risingCancel != 0u)
		{
			g_qcState.open = false;
			*gcButtons &= static_cast<uint16_t>(~0x0200u);
			return;
		}

		// Map GC D-pad bits to QuickChat directions (0=up, 1=right, 2=down, 3=left).
		int pressedDir = -1;
		if (risingDpad & 0x0008u) pressedDir = 0;      // Up
		else if (risingDpad & 0x0002u) pressedDir = 1; // Right
		else if (risingDpad & 0x0004u) pressedDir = 2; // Down
		else if (risingDpad & 0x0001u) pressedDir = 3; // Left

		if (pressedDir >= 0)
		{
			if (!g_qcState.open)
			{
				if (QuickChatGroupHasAnyLocked(pressedDir))
				{
					g_qcState.open = true;
					g_qcState.group = pressedDir;
					g_qcState.sinceMs = nowMs;
					g_qcState.lastPressMs = nowMs;
					*gcButtons &= static_cast<uint16_t>(~0x000Fu);
				}
			}
			else
			{
				const size_t idx = static_cast<size_t>(g_qcState.group) * 4u + static_cast<size_t>(pressedDir);
				g_qcState.open = false;
				g_qcState.lastPressMs = nowMs;
				*gcButtons &= static_cast<uint16_t>(~0x000Fu);
				if (idx < Detail::g_qcPhrases.size() && !Detail::g_qcPhrases[idx].empty())
					g_qcState.pendingSend = Detail::g_qcPhrases[idx];
			}
		}
		else if (g_qcState.open && curDpad != 0u)
		{
			*gcButtons &= static_cast<uint16_t>(~0x000Fu);
		}
	}

	BrawlOnlineCore::QuickChatView QuickChatTick(std::string& sentTextOut)
	{
		sentTextOut.clear();
		std::string toSend;
		BrawlOnlineCore::QuickChatView v{};
		{
			std::lock_guard lk(Detail::g_mtx);
			if (Detail::g_qcOnCss && !Detail::IsActiveMatchForNonBlockingIpcLocked())
				QuickChatEnsureLoadedLocked(false);
			const uint64_t nowMs = QuickChatNowMs();
			if (g_qcState.open && (nowMs - g_qcState.lastPressMs) >= kQuickChatOpenMs)
				g_qcState.open = false;
			if (!g_qcState.pendingSend.empty())
			{
				toSend = std::move(g_qcState.pendingSend);
				g_qcState.pendingSend.clear();
			}
			v.open = g_qcState.open;
			v.group = g_qcState.group;
			v.sinceMs = g_qcState.sinceMs;
			v.lastPressMs = g_qcState.lastPressMs;
			v.nowMs = nowMs;
			v.openMs = kQuickChatOpenMs;
			v.messages = Detail::g_qcPhrases;
		}
		if (!toSend.empty())
		{
			sentTextOut = toSend;
			(void)ChatSend(toSend);
		}
		return v;
	}

	bool QuickChatSendDirect(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		sentTextOut.clear();
		if (group >= 4u || dir >= 4u)
			return false;
		std::string phrase;
		{
			std::lock_guard lk(Detail::g_mtx);
			QuickChatEnsureLoadedLocked(true);
			const size_t idx = static_cast<size_t>(group) * 4u + static_cast<size_t>(dir);
			if (idx >= Detail::g_qcPhrases.size() || Detail::g_qcPhrases[idx].empty())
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

	// ---- Spectate (implemented in CoreBackendSpectate.cpp) ----

	// .sm4rep v3 Replay Recording & Playback moved to CoreBackendReplay.cpp.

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
			if (!Detail::g_initialized || Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
			    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess() || Detail::g_officialRulesetsFetchInFlight)
			{
				return;
			}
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
			if (!Detail::g_initialized || Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
			    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess() || Detail::g_serverStatusFetchInFlight)
			{
				return;
			}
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

	void RegisterGcAdapterPollStatsProvider(std::function<GcAdapterPollStatsSnapshot()> cb)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_gcAdapterPollStatsProvider = std::move(cb);
	}

	void RegisterWindowFocusProvider(std::function<bool()> cb)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_windowFocusIpc.provider = std::move(cb);
		if (Detail::g_windowFocusIpc.provider)
		{
			const bool focused = Detail::g_windowFocusIpc.provider();
			Detail::g_windowFocusIpc.reportedFocused.store(focused, std::memory_order_release);
			Detail::g_windowFocusIpc.hasReported.store(true, std::memory_order_release);
			Detail::g_windowFocusIpc.flushPending.store(true, std::memory_order_release);
			if (Detail::g_initialized)
				Detail::WriteGameStatusLocked(true);
		}
	}

	void NotifyWindowFocusChanged(bool focused)
	{
		const bool hadPrior = Detail::g_windowFocusIpc.hasReported.exchange(true, std::memory_order_acq_rel);
		const bool prev = Detail::g_windowFocusIpc.reportedFocused.exchange(focused, std::memory_order_acq_rel);
		if (hadPrior && prev == focused)
			return;
		Detail::g_windowFocusIpc.flushPending.store(true, std::memory_order_release);
		// Non-blocking try_lock on the UI thread so wxEVT_ACTIVATE_APP never stalls;
		// if g_mtx is contended, flushPending guarantees immediate flush
		// on the next status poll bypassing the 250ms throttle.
		std::unique_lock lk(Detail::g_mtx, std::try_to_lock);
		if (lk.owns_lock() && Detail::g_initialized)
			Detail::WriteGameStatusLocked(true);
	}

	void ResetWindowFocusStateForTest() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_windowFocusIpc.provider = nullptr;
		Detail::g_windowFocusIpc.hasReported.store(false, std::memory_order_release);
		Detail::g_windowFocusIpc.reportedFocused.store(false, std::memory_order_release);
		Detail::g_windowFocusIpc.flushPending.store(false, std::memory_order_release);
		Detail::g_windowFocusIpc.hasWritten = false;
		Detail::g_windowFocusIpc.writtenFocused = false;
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

	std::string SanitizeMatchTelemetryHardwareLabel(std::string_view raw, size_t maxLen)
	{
		std::string out;
		out.reserve(std::min<size_t>(raw.size(), maxLen));
		bool prevSpace = true;
		for (char c : raw)
		{
			const unsigned char u = static_cast<unsigned char>(c);
			if (u == ' ' || u == '\t' || u == '\r' || u == '\n')
			{
				if (!prevSpace && out.size() < maxLen)
				{
					out.push_back(' ');
					prevSpace = true;
				}
				continue;
			}
			if (u < 0x20u || u > 0x7Eu)
				continue;
			if (out.size() >= maxLen)
				break;
			out.push_back(c);
			prevSpace = false;
		}
		while (!out.empty() && out.back() == ' ')
			out.pop_back();
		return out;
	}

	std::string SanitizeMatchTelemetryGpuDriver(std::string_view raw, size_t maxLen)
	{
		std::string out;
		out.reserve(std::min<size_t>(raw.size(), maxLen));
		for (char c : raw)
		{
			const unsigned char u = static_cast<unsigned char>(c);
			const bool ok =
				(u >= 'A' && u <= 'Z') ||
				(u >= 'a' && u <= 'z') ||
				(u >= '0' && u <= '9') ||
				c == '.' || c == '-' || c == '_';
			if (!ok)
				continue;
			if (out.size() >= maxLen)
				break;
			out.push_back(c);
		}
		return out;
	}

	std::string NormalizeMatchTelemetryShaderPipelineMode(std::string_view raw)
	{
		const std::string clean = SanitizeMatchTelemetryPerfMode(raw, 32u);
		if (clean.empty())
			return {};
		if (clean == "stateless_gpl_spirv" ||
			clean == "stateless_gpl_glsl" ||
			clean == "legacy_gpl" ||
			clean == "monolithic" ||
			clean == "unknown")
		{
			return clean;
		}
		return "unknown";
	}

	std::string NormalizeMatchTelemetryShaderProbeResult(std::string_view raw)
	{
		const std::string clean = SanitizeMatchTelemetryPerfMode(raw, 40u);
		if (clean.empty())
			return {};
		if (clean == "pass_stateless_gpl_spirv" ||
			clean == "pass_legacy_gpl" ||
			clean == "cached_stateless_gpl_spirv" ||
			clean == "cached_legacy_gpl" ||
			clean == "cached_monolithic" ||
			clean == "demoted_legacy_gpl" ||
			clean == "demoted_monolithic" ||
			clean == "crashed_recovered_legacy_gpl" ||
			clean == "crashed_recovered_monolithic" ||
			clean == "skipped_user_override" ||
			clean == "skipped_unsupported_hw" ||
			clean == "skipped_broken_radv" ||
			clean == "skipped_device_fallback")
		{
			return clean;
		}
		return {};
	}

	std::string NormalizeMatchTelemetryShaderProbeFallbackReason(std::string_view raw)
	{
		const std::string clean = SanitizeMatchTelemetryPerfMode(raw, 40u);
		if (clean.empty())
			return {};
		if (clean == "crashed_in_probe" ||
			clean == "missing_entry_points" ||
			clean == "vk_resource_alloc_failed" ||
			clean == "shader_module_create_failed" ||
			clean == "pipeline_lib_create_failed" ||
			clean == "pipeline_link_failed" ||
			clean == "slow_fast_link" ||
			clean == "queue_submit_failed" ||
			clean == "device_lost" ||
			clean == "fence_timeout" ||
			clean == "q0_tex_uv_varyings" ||
			clean == "q1_eds_cull_depth" ||
			clean == "q2_eds_topo_stencil_kill" ||
			clean == "q3_fo_blend" ||
			clean == "legacy_q0_fast_link" ||
			clean == "legacy_q1_lto_link" ||
			clean == "legacy_slow_fast_link" ||
			clean == "broken_mesa_radv" ||
			clean == "injected_fault")
		{
			return clean;
		}
		return {};
	}

	std::string SanitizeMatchTelemetryPerfMode(std::string_view raw, size_t maxLen)
	{
		std::string out;
		out.reserve(std::min<size_t>(raw.size(), maxLen));
		for (char c : raw)
		{
			const unsigned char u = static_cast<unsigned char>(c);
			char lower = c;
			if (u >= 'A' && u <= 'Z')
				lower = static_cast<char>(u + ('a' - 'A'));
			const unsigned char lu = static_cast<unsigned char>(lower);
			if ((lu >= 'a' && lu <= 'z') || (lu >= '0' && lu <= '9') || lower == '-' || lower == '_')
			{
				if (out.size() >= maxLen)
					break;
				out.push_back(lower);
			}
		}
		return out;
	}

	std::string ResolveMatchTelemetryPerfMode(
		const char* envOverride,
		const std::vector<std::pair<std::string, std::string>>& activePackNameAndPreset)
	{
		auto toLowerAscii = [](std::string_view s) {
			std::string out;
			out.reserve(s.size());
			for (char c : s)
			{
				const unsigned char u = static_cast<unsigned char>(c);
				if (u >= 'A' && u <= 'Z')
					out.push_back(static_cast<char>(u + ('a' - 'A')));
				else
					out.push_back(c);
			}
			return out;
		};

		if (envOverride && envOverride[0] != '\0')
		{
			const std::string envClean = SanitizeMatchTelemetryPerfMode(envOverride, 24u);
			if (envClean == "potato")
				return "540p";
			if (envClean == "balanced")
				return "720p";
			if (!envClean.empty() && envClean != "off" && envClean != "default")
				return envClean;
		}

		std::string detectedRes;
		std::string lowSpecFallback;
		for (const auto& [packName, presetName] : activePackNameAndPreset)
		{
			const std::string pLow = toLowerAscii(packName);
			const std::string vLow = toLowerAscii(presetName);
			const bool isResPack =
				pLow.find("resolution") != std::string::npos ||
				pLow.find("4glorydisplay") != std::string::npos ||
				pLow.find("graphics") != std::string::npos;
			if (isResPack && !vLow.empty())
			{
				if (vLow.find("540p") != std::string::npos || vLow.find("960x540") != std::string::npos)
					detectedRes = "540p";
				else if (vLow.find("720p") != std::string::npos || vLow.find("1280x720") != std::string::npos)
					detectedRes = "720p";
				else if (vLow.find("900p") != std::string::npos || vLow.find("1600x900") != std::string::npos)
					detectedRes = "900p";
				else if (vLow.find("1440p") != std::string::npos || vLow.find("2560x1440") != std::string::npos)
					detectedRes = "1440p";
				else if (vLow.find("2160p") != std::string::npos || vLow.find("3840x2160") != std::string::npos || vLow.find("4k") != std::string::npos)
					detectedRes = "2160p";
				else if (vLow.find("1080p") != std::string::npos || vLow.find("1920x1080") != std::string::npos)
					detectedRes = "1080p";
			}
			if (pLow.find("lowspec") != std::string::npos || pLow.find("low-spec") != std::string::npos)
			{
				if (vLow.find("potato") != std::string::npos)
					lowSpecFallback = "540p";
				else if (vLow.find("balanced") != std::string::npos)
					lowSpecFallback = "720p";
			}
		}
		if (!detectedRes.empty())
			return detectedRes;
		if (!lowSpecFallback.empty())
			return lowSpecFallback;
		return "1080p";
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
		{
			picojson::array fightersArr;
			fightersArr.reserve(std::min<size_t>(payload.fighterIds.size(), kMatchTelemetryMaxFighters));
			for (uint16_t fid : payload.fighterIds)
			{
				if (fid > kMatchTelemetryMaxFighterId)
					continue;
				fightersArr.emplace_back(static_cast<double>(fid));
				if (fightersArr.size() >= kMatchTelemetryMaxFighters)
					break;
			}
			if (!fightersArr.empty())
				o["fighter_ids"] = picojson::value(std::move(fightersArr));
			else
				o["fighter_ids"] = picojson::value();
		}

		// Optional CPU-vs-Wall-vs-Shader-In-Match performance and anonymized hardware context
		auto putOptU32 = [&](const char* key, const std::optional<uint32_t>& val, uint32_t maxVal) {
			if (val.has_value())
				o[key] = picojson::value(static_cast<double>(std::min<uint32_t>(*val, maxVal)));
			else
				o[key] = picojson::value();
		};
		auto putOptU64 = [&](const char* key, const std::optional<uint64_t>& val, uint64_t maxVal) {
			if (val.has_value())
				o[key] = picojson::value(static_cast<double>(std::min<uint64_t>(*val, maxVal)));
			else
				o[key] = picojson::value();
		};
		auto putOptFrameMs = [&](const char* key, const std::optional<double>& val) {
			if (val.has_value() && std::isfinite(*val))
			{
				const double clamped = std::clamp(*val, 0.0, 60000.0);
				const double rounded = std::round(clamped * 10.0) / 10.0;
				o[key] = picojson::value(rounded);
			}
			else
			{
				o[key] = picojson::value();
			}
		};
		putOptU32("sim_p50_us", payload.simP50Us, 60000000u);
		putOptU32("sim_p95_us", payload.simP95Us, 60000000u);
		putOptU32("sim_p99_us", payload.simP99Us, 60000000u);
		putOptU32("resim_max_us", payload.resimMaxUs, 60000000u);
		putOptFrameMs("frame_p50_ms", payload.frameP50Ms);
		putOptFrameMs("frame_p95_ms", payload.frameP95Ms);
		putOptFrameMs("frame_p99_ms", payload.frameP99Ms);
		putOptFrameMs("frame_max_ms", payload.frameMaxMs);
		putOptU32("hitches_20ms", payload.hitches20ms, 10000000u);
		putOptU32("hitches_33ms", payload.hitches33ms, 10000000u);
		putOptU64("live_sim_frames", payload.liveSimFrames, 10000000ull);
		putOptU64("live_swaps_presented", payload.liveSwapsPresented, 10000000ull);
		putOptU64("live_swaps_aborted", payload.liveSwapsAborted, 10000000ull);
		putOptU64("present_hold_neg_elapsed", payload.presentHoldNegElapsed, 10000000ull);
		putOptFrameMs("present_p50_ms", payload.presentP50Ms);
		putOptFrameMs("present_p95_ms", payload.presentP95Ms);
		putOptFrameMs("present_p99_ms", payload.presentP99Ms);
		if (payload.shaderSyncStallsInMatch.has_value())
		{
			uint64_t inMatch = std::min<uint64_t>(*payload.shaderSyncStallsInMatch, 1000000000u);
			if (payload.shaderSyncStalls.has_value())
				inMatch = std::min<uint64_t>(inMatch, *payload.shaderSyncStalls);
			o["shader_sync_stalls_in_match"] = picojson::value(static_cast<double>(inMatch));
		}
		else
		{
			o["shader_sync_stalls_in_match"] = picojson::value();
		}
		if (payload.cpuModel.has_value())
		{
			const std::string clean = SanitizeMatchTelemetryHardwareLabel(*payload.cpuModel, 96u);
			o["cpu_model"] = clean.empty() ? picojson::value() : picojson::value(clean);
		}
		else
		{
			o["cpu_model"] = picojson::value();
		}
		if (payload.cpuCores.has_value() && *payload.cpuCores > 0u)
			o["cpu_cores"] = picojson::value(static_cast<double>(std::clamp<uint32_t>(*payload.cpuCores, 1u, 1024u)));
		else
			o["cpu_cores"] = picojson::value();
		if (payload.gpuName.has_value())
		{
			const std::string clean = SanitizeMatchTelemetryHardwareLabel(*payload.gpuName, 96u);
			o["gpu_name"] = clean.empty() ? picojson::value() : picojson::value(clean);
		}
		else
		{
			o["gpu_name"] = picojson::value();
		}
		if (payload.gpuDriver.has_value())
		{
			const std::string clean = SanitizeMatchTelemetryGpuDriver(*payload.gpuDriver, 48u);
			o["gpu_driver"] = clean.empty() ? picojson::value() : picojson::value(clean);
		}
		else
		{
			o["gpu_driver"] = picojson::value();
		}
		if (payload.shaderPipelineMode.has_value())
		{
			const std::string clean = NormalizeMatchTelemetryShaderPipelineMode(*payload.shaderPipelineMode);
			o["shader_pipeline_mode"] = clean.empty() ? picojson::value() : picojson::value(clean);
		}
		else
		{
			o["shader_pipeline_mode"] = picojson::value();
		}
		if (payload.shaderProbeResult.has_value())
		{
			const std::string clean = NormalizeMatchTelemetryShaderProbeResult(*payload.shaderProbeResult);
			o["shader_probe_result"] = clean.empty() ? picojson::value() : picojson::value(clean);
		}
		else
		{
			o["shader_probe_result"] = picojson::value();
		}
		if (payload.shaderProbeTimeUs.has_value())
		{
			const uint64_t clampedUs = std::min<uint64_t>(*payload.shaderProbeTimeUs, 60000000ull);
			o["shader_probe_time_us"] = picojson::value(static_cast<double>(clampedUs));
		}
		else
		{
			o["shader_probe_time_us"] = picojson::value();
		}
		if (payload.shaderProbeFallbackReason.has_value())
		{
			const std::string clean = NormalizeMatchTelemetryShaderProbeFallbackReason(*payload.shaderProbeFallbackReason);
			o["shader_probe_fallback_reason"] = clean.empty() ? picojson::value() : picojson::value(clean);
		}
		else
		{
			o["shader_probe_fallback_reason"] = picojson::value();
		}
		if (payload.shaderProbeSchemaVer.has_value() && *payload.shaderProbeSchemaVer > 0u)
		{
			const uint32_t clampedVer = std::clamp<uint32_t>(*payload.shaderProbeSchemaVer, 1u, 32767u);
			o["shader_probe_schema_ver"] = picojson::value(static_cast<double>(clampedVer));
		}
		else
		{
			o["shader_probe_schema_ver"] = picojson::value();
		}
		if (payload.ramGb.has_value() && *payload.ramGb > 0u)
			o["ram_gb"] = picojson::value(static_cast<double>(std::clamp<uint32_t>(*payload.ramGb, 1u, 16384u)));
		else
			o["ram_gb"] = picojson::value();
		if (payload.perfMode.has_value())
		{
			const std::string clean = SanitizeMatchTelemetryPerfMode(*payload.perfMode, 24u);
			o["perf_mode"] = clean.empty() ? picojson::value() : picojson::value(clean);
		}
		else
		{
			o["perf_mode"] = picojson::value();
		}
		if (payload.core2Enabled.has_value())
			o["core2_enabled"] = picojson::value(*payload.core2Enabled);
		else
			o["core2_enabled"] = picojson::value();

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
