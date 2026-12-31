// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/CoreBackendReplay.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"

#include <picojson.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace ForGloryOnline::CoreBackend
{
	namespace
	{
		uint64_t SpectateMonotonicNowUs() noexcept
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

		bool IsHex16Lower(std::string_view sv) noexcept
		{
			if (sv.size() != 16u)
				return false;
			for (char c : sv)
			{
				if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
					return false;
			}
			return true;
		}

		std::string FormatHex16Lower(uint64_t v)
		{
			char buf[20]{};
			std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
			return std::string(buf);
		}

		std::string SanitizeStreamIdToken(std::string_view raw)
		{
			std::string out;
			out.reserve(std::min<size_t>(raw.size(), 128u));
			for (char c : raw)
			{
				if (out.size() >= 128u)
					break;
				const unsigned char u = static_cast<unsigned char>(c);
				if ((u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '-' || u == '_')
					out.push_back(c);
			}
			return out.empty() ? std::string("smash4") : out;
		}

		bool ParseSpectateRoleName(std::string_view raw, smash4_online::SpectateRole& out) noexcept
		{
			const std::string lower = Detail::ToLowerAscii(Detail::TrimAscii(raw));
			if (lower == "primary")
			{
				out = smash4_online::SpectateRole::kPrimary;
				return true;
			}
			if (lower == "witness")
			{
				out = smash4_online::SpectateRole::kWitness;
				return true;
			}
			if (lower == "standby")
			{
				out = smash4_online::SpectateRole::kStandby;
				return true;
			}
			if (lower == "none")
			{
				out = smash4_online::SpectateRole::kNone;
				return true;
			}
			return false;
		}

		std::string NormalizeOfferMode(std::string_view raw, bool hasRoomCode, bool isTeams)
		{
			const std::string lower = Detail::ToLowerAscii(Detail::TrimAscii(raw));
			if (lower == "ranked" || lower == "ranked_1v1")
				return "ranked";
			if (lower == "unranked" || lower == "for_glory_1v1" || lower == "for_glory_smash" || lower == "for_fun_smash")
				return "unranked";
			if (lower == "direct")
				return "direct";
			if (lower == "doubles" || lower == "twos" || lower == "2v2" || lower == "teams" ||
			    lower == "for_glory_team" || lower == "for_fun_team")
				return "doubles";
			if (lower == "room" || lower == "with_friends")
				return isTeams ? "doubles" : "room";
			if (isTeams)
				return "doubles";
			return hasRoomCode ? "room" : "direct";
		}

		std::string ResolveDefaultModeFromStateLocked(bool isTeams, bool hasRoomCode)
		{
			if (isTeams)
				return "doubles";
			if (hasRoomCode || Detail::g_room.inRoom)
				return "room";
			switch (Detail::g_searchMode)
			{
			case BrawlOnlineCore::SearchMode::Ranked:   return "ranked";
			case BrawlOnlineCore::SearchMode::Unranked: return "unranked";
			case BrawlOnlineCore::SearchMode::Direct:   return "direct";
			case BrawlOnlineCore::SearchMode::Teams:
			case BrawlOnlineCore::SearchMode::Twos:     return "doubles";
			case BrawlOnlineCore::SearchMode::Party:    return "room";
			default:                                    return "direct";
			}
		}

		// Lean HTTP error backoff + latest telemetry bridge.
		// smash4_online::SpectateUploader is the SINGLE authoritative LEDBAT, rollback/stall pause,
		// 4s futile-pause, 5s/2s clean resume, and 3-strike permanent-disable state machine!
		struct SpectateHttpErrorBackoff
		{
			// Expire cached HTTPS ingest RTT after 2.0s without a completed upload so idle or
			// paused ticks never freeze a transient RTT spike permanently in kLedbatDelay.
			static constexpr uint64_t kIngestRttStaleUs = 2'000'000ull;

			std::mutex mtx;
			float lastIngestRttMs = 0.0f;
			uint64_t lastIngestRttAtUs = 0ull;
			float lastPeerRttMs = 0.0f;
			uint32_t lastRollbackDepth = 0u;
			uint32_t lastStallMs = 0u;
			uint32_t httpErrorStreak = 0u;
			uint64_t backoffUntilUs = 0ull;
			ForGloryOnline::Extensions::RollingRollbackWindow60f recentRbWindow{};

			void Reset() noexcept
			{
				std::lock_guard lk(mtx);
				lastIngestRttMs = 0.0f;
				lastIngestRttAtUs = 0ull;
				lastPeerRttMs = 0.0f;
				lastRollbackDepth = 0u;
				lastStallMs = 0u;
				httpErrorStreak = 0u;
				backoffUntilUs = 0ull;
				recentRbWindow.Reset();
			}

			bool ExpireStaleIngestRttLocked(uint64_t nowUs) noexcept
			{
				if (lastIngestRttMs <= 0.0f)
					return false;
				if (lastIngestRttAtUs == 0ull || nowUs < lastIngestRttAtUs ||
				    (nowUs - lastIngestRttAtUs) >= kIngestRttStaleUs)
				{
					lastIngestRttMs = 0.0f;
					lastIngestRttAtUs = 0ull;
					return true;
				}
				return false;
			}

			void RecordHttpOutcome(bool ok, float rttMs, uint64_t nowUs, smash4_online::SpectateLinkTelemetry& outTel) noexcept
			{
				std::lock_guard lk(mtx);
				if (ok && std::isfinite(rttMs) && rttMs > 0.0f)
				{
					httpErrorStreak = 0u;
					backoffUntilUs = 0ull;
					lastIngestRttMs = rttMs;
					lastIngestRttAtUs = nowUs;
				}
				else
				{
					(void)ExpireStaleIngestRttLocked(nowUs);
					if (!ok)
					{
						++httpErrorStreak;
						const uint64_t shift = std::min<uint64_t>(httpErrorStreak - 1u, 3u);
						backoffUntilUs = nowUs + (1'000'000ull << shift); // 1s -> 2s -> 4s -> 8s
					}
				}
				outTel.ingest_rtt_ms = lastIngestRttMs;
				outTel.peer_rtt_ms = lastPeerRttMs;
				outTel.recent_rollback_depth = lastRollbackDepth;
				outTel.transport_stall_ms = lastStallMs;
				outTel.own_late_pct = (lastStallMs > 20u) ? 10.0f : 0.0f;
			}

			void ObserveTransportMetrics(uint64_t nowUs,
			                             float peerRttMs,
			                             uint64_t simFrame,
			                             uint64_t rollbacksTriggered,
			                             uint64_t rollbackFramesTotal,
			                             uint64_t maxRollbackDepth,
			                             uint64_t stallMs,
			                             smash4_online::SpectateLinkTelemetry& outTel) noexcept
			{
				std::lock_guard lk(mtx);
				(void)ExpireStaleIngestRttLocked(nowUs);
				if (std::isfinite(peerRttMs) && peerRttMs > 0.0f)
					lastPeerRttMs = peerRttMs;
				const uint32_t recentRb = static_cast<uint32_t>(recentRbWindow.Observe(
					simFrame, rollbacksTriggered, rollbackFramesTotal, maxRollbackDepth));
				lastRollbackDepth = recentRb;
				lastStallMs = static_cast<uint32_t>(std::min<uint64_t>(stallMs, UINT32_MAX));
				outTel.ingest_rtt_ms = lastIngestRttMs;
				outTel.peer_rtt_ms = lastPeerRttMs;
				outTel.recent_rollback_depth = recentRb;
				outTel.transport_stall_ms = lastStallMs;
				outTel.own_late_pct = (stallMs > 20u) ? 10.0f : 0.0f;
			}

			bool ExpireStaleIngestRttIfNeeded(uint64_t nowUs, smash4_online::SpectateLinkTelemetry& outTel) noexcept
			{
				std::lock_guard lk(mtx);
				if (!ExpireStaleIngestRttLocked(nowUs))
					return false;
				outTel.ingest_rtt_ms = lastIngestRttMs;
				outTel.peer_rtt_ms = lastPeerRttMs;
				outTel.recent_rollback_depth = lastRollbackDepth;
				outTel.transport_stall_ms = lastStallMs;
				outTel.own_late_pct = (lastStallMs > 20u) ? 10.0f : 0.0f;
				return true;
			}

			bool CanDispatch(uint64_t nowUs) noexcept
			{
				std::lock_guard lk(mtx);
				return backoffUntilUs == 0ull || nowUs >= backoffUntilUs;
			}
		};

		// Spectate state guarded by Detail::g_mtx, except g_spectateUploader consumer methods which
		// use the dedicated leaf mutex g_spectateUploaderMtx so async HTTP callbacks never contend
		// with or recursively acquire Detail::g_mtx (and SPSC ring push stays wait-free on 60 Hz sim).
		std::mutex g_spectateUploaderMtx;
		smash4_online::SpectateUploader g_spectateUploader;
		bool g_spectateWatching = false;
		bool g_spectateUploadEnabled = false;
		std::string g_spectateStreamId;
		std::string g_spectateCanonicalMatchId;
		std::string g_spectateBaseUrl;
		std::vector<std::pair<std::string, std::string>> g_spectatePostHeaders;
		uint8_t g_spectateLocalSlot = 0u;
		uint32_t g_spectateGameNum = 1u;
		uint8_t g_spectateNumPlayers = 2u;
		uint32_t g_spectateLastChunksEmitted = 0u;
		bool g_spectateOfferSent = false;
		std::atomic<bool> g_spectateStopSent{ false };
		SpectateChunkSinkFn g_spectateChunkSink;
		std::mutex g_spectateHttpSinkMtx;
		SpectateHttpSinkFn g_spectateHttpSinkForTest;
		std::atomic<uint64_t> g_spectateGeneration{ 1ull };
		// Strictly <= 1 in-flight async WinHTTP spectate upload job at a time (BrawlOnline cap),
		// using a monotonic token + 6s stale watchdog so a dropped queue job can never wedge uploads.
		std::atomic<uint64_t> g_spectateActiveHttpToken{ 0ull };
		std::atomic<uint64_t> g_spectateActiveHttpSinceUs{ 0ull };
		std::atomic<uint64_t> g_spectateNextHttpToken{ 1ull };
		std::atomic<bool> g_spectateDrainingForStop{ false };
		std::atomic<bool> g_spectateSuppressHttpOnStop{ false };
		std::atomic<bool> g_spectateDrainShutdown{ false };
		std::atomic<uint32_t> g_spectateLastStopTimeoutMs{ 0u };
		constexpr uint64_t kSpectateHttpStaleReclaimUs = 6000000ull;
		constexpr uint32_t kSpectateChunkHttpTimeoutMs = 4000u;
		constexpr uint32_t kSpectateStopHttpTimeoutMs = 2000u;
		constexpr size_t kMaxSpectateDrainItems = 256u;
		constexpr uint8_t kSpectateChunkMaxRetries = 2u;
		constexpr uint32_t kSpectateMaxResyncsPerGen = 8u;
		std::atomic<uint32_t> g_spectateResyncCountThisGen{ 0u };
		SpectateHttpErrorBackoff g_spectateHttpBackoff;

		enum class SpectateDrainKind : uint8_t
		{
			kChunk = 0u,
			kControlStop = 1u,
			kOffer = 2u,
		};

		struct SpectateDrainItem
		{
			SpectateDrainKind kind = SpectateDrainKind::kChunk;
			uint64_t gen = 0ull;
			std::string streamId;
			uint64_t streamEpoch = 0ull;
			std::string url;
			std::string bodyJson;
			std::vector<std::pair<std::string, std::string>> headers;
			size_t wireByteLen = 0u;
			uint32_t timeoutMs = kSpectateChunkHttpTimeoutMs;
			bool parseRoleReply = false;
			uint8_t slot = 0u;
			bool isFramesChunk = false;
			uint8_t retriesLeft = 0u;
			uint8_t retryCount = 0u;
			uint64_t notBeforeUs = 0ull;
		};

		// Dedicated FIFO async drain buffer for postGameDrain chunks + S4SE (+ trailing /stop on
		// set end, or same-stream Game 2+ /offer queued behind Game 1 drain) so post-game drain
		// never floods the shared 32-item g_httpQueue synchronously.
		std::mutex g_spectateDrainMtx;
		std::deque<SpectateDrainItem> g_spectateDrainQueue;
		std::string g_spectateDrainStreamId;
		uint64_t g_spectateDrainStreamEpoch = 0ull;

		// Deferred HTTP dispatch collector: ensures cbs.on_chunk / cbs.on_control NEVER invoke
		// DispatchSpectateHttpAsync or PumpSpectateDrainQueue while holding non-recursive
		// g_spectateUploaderMtx (eliminates deadlock on synchronous test HTTP sinks and keeps
		// lock scopes strictly O(1)).
		struct DeferredSpectateHttpReq
		{
			std::string method;
			std::string url;
			std::string bodyJson;
			std::vector<std::pair<std::string, std::string>> headers;
			std::function<void(smash4_online::HttpPostResponse)> cb;
			uint32_t timeoutMs = kSpectateChunkHttpTimeoutMs;
		};
		struct ScopedDeferredSpectateHttp;
		thread_local ScopedDeferredSpectateHttp* tl_deferredSpectateHttp = nullptr;

		struct DeferredStopAfterResume
		{
			bool armed = false;
			uint64_t gen = 0ull;
			std::string streamId;
			uint64_t streamEpoch = 0ull;
			std::string url;
			std::string bodyJson;
			std::vector<std::pair<std::string, std::string>> headers;
		};
		std::mutex g_spectateDeferredStopMtx;
		DeferredStopAfterResume g_spectateDeferredStop;

		void HandleSpectateRoleReplyHttp(uint64_t gen, bool shouldParse, smash4_online::HttpPostResponse resp);
		void PumpSpectateDrainQueue(uint64_t nowUs = 0ull);
		std::string BuildLiveChunkJson(uint8_t slot, std::string dataB64);

		bool HasPendingSpectateDrainItems() noexcept
		{
			std::lock_guard dlk(g_spectateDrainMtx);
			return !g_spectateDrainQueue.empty();
		}

		void EnqueueSpectateDrainItem(SpectateDrainItem item)
		{
			std::lock_guard dlk(g_spectateDrainMtx);
			if (g_spectateDrainQueue.size() >= kMaxSpectateDrainItems)
			{
				// Never drop an offer or stop marker; drop oldest frame chunk if safety cap is ever hit.
				auto it = std::find_if(g_spectateDrainQueue.begin(), g_spectateDrainQueue.end(),
					[](const SpectateDrainItem& q) { return q.kind == SpectateDrainKind::kChunk; });
				if (it != g_spectateDrainQueue.end())
					g_spectateDrainQueue.erase(it);
				else
					g_spectateDrainQueue.pop_front();
			}
			g_spectateDrainQueue.push_back(std::move(item));
		}

		bool EnqueueSpectateRetryItemFrontIfCurrentStream(SpectateDrainItem item)
		{
			std::lock_guard dlk(g_spectateDrainMtx);
			if (item.streamEpoch == 0ull || item.streamEpoch != g_spectateDrainStreamEpoch ||
			    item.streamId.empty() || item.streamId != g_spectateDrainStreamId)
				return false;
			if (g_spectateDrainQueue.size() >= kMaxSpectateDrainItems)
			{
				auto it = std::find_if(g_spectateDrainQueue.rbegin(), g_spectateDrainQueue.rend(),
					[](const SpectateDrainItem& q) { return q.kind == SpectateDrainKind::kChunk; });
				if (it != g_spectateDrainQueue.rend())
					g_spectateDrainQueue.erase(std::next(it).base());
				else
					g_spectateDrainQueue.pop_back();
			}
			g_spectateDrainQueue.push_front(std::move(item));
			return true;
		}

		void PrependResyncHeaderForDroppedChunk(uint64_t gen,
		                                        const std::string& streamId,
		                                        uint64_t streamEpoch,
		                                        const std::string& chunkUrl,
		                                        uint8_t slot,
		                                        const std::vector<std::pair<std::string, std::string>>& headers,
		                                        uint64_t notBeforeUs)
		{
			if (g_spectateDrainShutdown.load(std::memory_order_acquire) ||
			    g_spectateGeneration.load(std::memory_order_acquire) != gen)
				return;
			if (g_spectateResyncCountThisGen.fetch_add(1u, std::memory_order_acq_rel) >= kSpectateMaxResyncsPerGen)
				return;

			bool drainHasQueuedFramesForGen = false;
			bool drainFrontAlreadyHeader = false;
			{
				std::lock_guard dlk(g_spectateDrainMtx);
				if (streamEpoch == 0ull || streamEpoch != g_spectateDrainStreamEpoch ||
				    streamId.empty() || streamId != g_spectateDrainStreamId)
					return;
				if (!g_spectateDrainQueue.empty() &&
				    g_spectateDrainQueue.front().kind == SpectateDrainKind::kChunk &&
				    g_spectateDrainQueue.front().gen == gen &&
				    !g_spectateDrainQueue.front().isFramesChunk)
				{
					drainFrontAlreadyHeader = true;
				}
				for (const auto& q : g_spectateDrainQueue)
				{
					if (q.kind == SpectateDrainKind::kChunk && q.gen == gen && q.isFramesChunk)
					{
						drainHasQueuedFramesForGen = true;
						break;
					}
				}
			}

			std::vector<uint8_t> hdrWire;
			{
				std::lock_guard ulk(g_spectateUploaderMtx);
				if (g_spectateGeneration.load(std::memory_order_acquire) != gen)
					return;
				if (g_spectateUploader.active())
					g_spectateUploader.request_resync_header();
				if (drainHasQueuedFramesForGen && !drainFrontAlreadyHeader)
					(void)g_spectateUploader.build_resync_header_chunk(hdrWire);
			}

			if (!hdrWire.empty() && !chunkUrl.empty())
			{
				SpectateDrainItem hdrItem{};
				hdrItem.kind = SpectateDrainKind::kChunk;
				hdrItem.gen = gen;
				hdrItem.streamId = streamId;
				hdrItem.streamEpoch = streamEpoch;
				hdrItem.url = chunkUrl;
				hdrItem.bodyJson = BuildLiveChunkJson(
					slot, EncodeBase64Standard(hdrWire.data(), hdrWire.size()));
				hdrItem.headers = headers;
				hdrItem.wireByteLen = 0u;
				hdrItem.timeoutMs = kSpectateChunkHttpTimeoutMs;
				hdrItem.slot = slot;
				hdrItem.isFramesChunk = false;
				hdrItem.retriesLeft = 1u;
				hdrItem.retryCount = 0u;
				hdrItem.notBeforeUs = notBeforeUs;
				(void)EnqueueSpectateRetryItemFrontIfCurrentStream(std::move(hdrItem));
			}
		}

		void DispatchSpectateHttpAsync(std::string method,
		                               std::string url,
		                               std::string bodyJson,
		                               std::vector<std::pair<std::string, std::string>> headers,
		                               std::function<void(smash4_online::HttpPostResponse)> cb,
		                               uint32_t timeoutMs = kSpectateChunkHttpTimeoutMs)
		{
			SpectateHttpSinkFn sinkCopy;
			{
				std::lock_guard lk(g_spectateHttpSinkMtx);
				sinkCopy = g_spectateHttpSinkForTest;
			}
			if (sinkCopy)
			{
				sinkCopy(method, url, bodyJson, headers, std::move(cb));
				return;
			}
			Detail::EnqueueHttpRequestAsync(
				std::move(method), std::move(url), std::move(bodyJson), std::move(headers), std::move(cb), timeoutMs);
		}

		struct ScopedDeferredSpectateHttp
		{
			std::vector<DeferredSpectateHttpReq> items;
			ScopedDeferredSpectateHttp* prev = nullptr;
			uint64_t nowUs = 0ull;
			bool pumpDrainAfterFlush = false;

			explicit ScopedDeferredSpectateHttp(uint64_t nowUsIn = 0ull) noexcept
				: prev(tl_deferredSpectateHttp), nowUs(nowUsIn)
			{
				tl_deferredSpectateHttp = this;
			}
			~ScopedDeferredSpectateHttp() noexcept
			{
				tl_deferredSpectateHttp = prev;
			}
			void FlushUnlocked(uint64_t flushNowUs = 0ull)
			{
				tl_deferredSpectateHttp = prev;
				auto local = std::move(items);
				items.clear();
				const bool doPump = pumpDrainAfterFlush;
				pumpDrainAfterFlush = false;
				const uint64_t effNowUs = (flushNowUs != 0ull) ? flushNowUs : nowUs;
				for (auto& r : local)
				{
					DispatchSpectateHttpAsync(
						std::move(r.method),
						std::move(r.url),
						std::move(r.bodyJson),
						std::move(r.headers),
						std::move(r.cb),
						r.timeoutMs);
				}
				if (doPump)
					PumpSpectateDrainQueue(effNowUs);
			}
		};

		void DispatchSpectateHttpOrDefer(std::string method,
		                                 std::string url,
		                                 std::string bodyJson,
		                                 std::vector<std::pair<std::string, std::string>> headers,
		                                 std::function<void(smash4_online::HttpPostResponse)> cb,
		                                 uint32_t timeoutMs = kSpectateChunkHttpTimeoutMs)
		{
			if (tl_deferredSpectateHttp != nullptr)
			{
				tl_deferredSpectateHttp->items.push_back(DeferredSpectateHttpReq{
					std::move(method),
					std::move(url),
					std::move(bodyJson),
					std::move(headers),
					std::move(cb),
					timeoutMs,
				});
				return;
			}
			DispatchSpectateHttpAsync(
				std::move(method), std::move(url), std::move(bodyJson), std::move(headers), std::move(cb), timeoutMs);
		}

		void ClearDeferredStopAfterResume(bool flushPendingStop = false)
		{
			DeferredStopAfterResume pending{};
			{
				std::lock_guard slk(g_spectateDeferredStopMtx);
				if (g_spectateDeferredStop.armed)
				{
					pending = std::move(g_spectateDeferredStop);
					g_spectateDeferredStop = {};
				}
			}
			if (flushPendingStop && pending.armed)
			{
				const uint64_t itemGen = pending.gen;
				g_spectateLastStopTimeoutMs.store(kSpectateStopHttpTimeoutMs, std::memory_order_release);
				DispatchSpectateHttpAsync(
					"POST",
					std::move(pending.url),
					std::move(pending.bodyJson),
					std::move(pending.headers),
					[itemGen](smash4_online::HttpPostResponse resp) {
						HandleSpectateRoleReplyHttp(itemGen, /*shouldParse=*/false, std::move(resp));
					},
					kSpectateStopHttpTimeoutMs);
			}
		}

		void ClearSpectateDrainQueue(bool flushPendingStop = false)
		{
			std::vector<SpectateDrainItem> pendingStops;
			{
				std::lock_guard dlk(g_spectateDrainMtx);
				if (flushPendingStop)
				{
					for (auto& item : g_spectateDrainQueue)
					{
						if (item.kind == SpectateDrainKind::kControlStop)
							pendingStops.push_back(std::move(item));
					}
				}
				g_spectateDrainQueue.clear();
			}
			for (auto& stopItem : pendingStops)
			{
				const uint64_t itemGen = stopItem.gen;
				const uint32_t timeoutMs = (stopItem.timeoutMs != 0u)
					? std::min<uint32_t>(stopItem.timeoutMs, kSpectateStopHttpTimeoutMs)
					: kSpectateStopHttpTimeoutMs;
				g_spectateLastStopTimeoutMs.store(timeoutMs, std::memory_order_release);
				DispatchSpectateHttpAsync(
					"POST",
					std::move(stopItem.url),
					std::move(stopItem.bodyJson),
					std::move(stopItem.headers),
					[itemGen](smash4_online::HttpPostResponse resp) {
						HandleSpectateRoleReplyHttp(itemGen, /*shouldParse=*/false, std::move(resp));
					},
					timeoutMs);
			}
		}

		std::string BuildLiveOfferJson(const SpectateMatchMeta& meta,
		                               const std::string& canonicalMatchId,
		                               const std::string& streamId,
		                               uint32_t numericMatchId,
		                               uint8_t localSlot,
		                               const std::string& modeStr,
		                               const std::string& regionStr,
		                               const std::string& manifestHex,
		                               const std::string& modKeyStr,
		                               const std::string& modLabelStr,
		                               const std::string& roomCodeStr,
		                               const std::vector<SpectateOfferPlayerMeta>& players)
		{
			picojson::object o;
			o["streamId"] = picojson::value(streamId);
			if (!canonicalMatchId.empty())
				o["matchId"] = picojson::value(canonicalMatchId);
			else
				o["matchId"] = picojson::value(static_cast<double>(numericMatchId));
			o["slot"] = picojson::value(static_cast<double>(localSlot));
			o["mode"] = picojson::value(modeStr);
			if (!regionStr.empty())
				o["region"] = picojson::value(regionStr);
			if (!manifestHex.empty())
				o["manifestSha256"] = picojson::value(manifestHex);
			if (!modKeyStr.empty())
				o["modKey"] = picojson::value(modKeyStr);
			if (!modLabelStr.empty())
				o["modLabel"] = picojson::value(modLabelStr);
			if (!roomCodeStr.empty())
				o["roomCode"] = picojson::value(roomCodeStr);
			o["bestOf"] = picojson::value(static_cast<double>(meta.bestOf));
			picojson::array scoreArr;
			scoreArr.emplace_back(static_cast<double>(meta.score[0]));
			scoreArr.emplace_back(static_cast<double>(meta.score[1]));
			o["score"] = picojson::value(std::move(scoreArr));
			o["listed"] = picojson::value(meta.listed);
			o["roomWatchEnabled"] = picojson::value(meta.roomWatchEnabled);

			picojson::array parr;
			for (const auto& p : players)
			{
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(p.slot));
				if (!p.uid.empty())
					po["uid"] = picojson::value(p.uid);
				po["displayName"] = picojson::value(p.displayName.empty() ? ("P" + std::to_string(p.slot + 1u)) : p.displayName);
				if (!p.connectCode.empty())
					po["connectCode"] = picojson::value(p.connectCode);
				po["fighterId"] = picojson::value(static_cast<double>(p.fighterId));
				po["costumeId"] = picojson::value(static_cast<double>(p.costumeId));
				po["teamId"] = picojson::value(static_cast<double>(p.teamId));
				parr.emplace_back(std::move(po));
			}
			o["players"] = picojson::value(std::move(parr));
			return picojson::value(std::move(o)).serialize();
		}

		std::string BuildLiveChunkJson(uint8_t slot, std::string dataB64)
		{
			picojson::object o;
			o["slot"] = picojson::value(static_cast<double>(slot));
			o["dataB64"] = picojson::value(std::move(dataB64));
			return picojson::value(std::move(o)).serialize();
		}

		std::string BuildLiveControlJson(uint8_t slot, std::string_view reason)
		{
			picojson::object o;
			o["slot"] = picojson::value(static_cast<double>(slot));
			o["reason"] = picojson::value(std::string(reason.substr(0u, 256u)));
			return picojson::value(std::move(o)).serialize();
		}

		bool ApplyRoleReplyJsonLocked(uint64_t expectedGen, const std::string& body)
		{
			if (g_spectateGeneration.load(std::memory_order_acquire) != expectedGen || !g_spectateUploader.active())
				return false;
			if (body.empty() || !Hygiene::ValidateJsonNestingDepth(body))
				return false;
			picojson::value v;
			if (!picojson::parse(v, body).empty() || !v.is<picojson::object>())
				return false;
			const auto& o = v.get<picojson::object>();
			const auto roleIt = o.find("role");
			if (roleIt == o.end() || !roleIt->second.is<std::string>())
				return false;
			smash4_online::SpectateRole role = smash4_online::SpectateRole::kNone;
			if (!ParseSpectateRoleName(roleIt->second.get<std::string>(), role))
				return false;
			int32_t fromFrame = -1;
			if (auto it = o.find("fromFrame"); it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
				fromFrame = static_cast<int32_t>(it->second.get<double>());
			uint32_t rateBps = 0u;
			if (auto it = o.find("rateBps"); it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()) && it->second.get<double>() > 0.0)
				rateBps = static_cast<uint32_t>(it->second.get<double>());
			g_spectateUploader.set_role(role, fromFrame, rateBps);
			return true;
		}

		void ApplyChunkResponseTakeoverLocked(uint64_t expectedGen, const std::string& body)
		{
			if (g_spectateGeneration.load(std::memory_order_acquire) != expectedGen || !g_spectateUploader.active())
				return;
			if (body.empty() || !Hygiene::ValidateJsonNestingDepth(body))
				return;
			picojson::value v;
			if (!picojson::parse(v, body).empty() || !v.is<picojson::object>())
				return;
			const auto& o = v.get<picojson::object>();
			const auto roleIt = o.find("assignedRole");
			if (roleIt == o.end() || !roleIt->second.is<std::string>())
				return;
			smash4_online::SpectateRole assigned = smash4_online::SpectateRole::kNone;
			if (!ParseSpectateRoleName(roleIt->second.get<std::string>(), assigned))
				return;
			int32_t fromFrame = -1;
			if (auto it = o.find("fromFrame"); it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
				fromFrame = static_cast<int32_t>(it->second.get<double>());
			uint32_t rateBps = 0u;
			if (auto it = o.find("rateBps"); it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()) && it->second.get<double>() > 0.0)
				rateBps = static_cast<uint32_t>(it->second.get<double>());
			g_spectateUploader.set_role(assigned, fromFrame, rateBps);
		}

		void HandleSpectateRoleReplyHttp(uint64_t gen, bool shouldParse, smash4_online::HttpPostResponse resp)
		{
			bool resolvedDeferredDrain = false;
			if (shouldParse)
			{
				ScopedDeferredSpectateHttp deferred;
				{
					std::lock_guard ulk(g_spectateUploaderMtx);
					if (g_spectateGeneration.load(std::memory_order_acquire) == gen && g_spectateUploader.active())
					{
						const auto preStats = g_spectateUploader.stats();
						const bool wasAwaitingResume = preStats.awaiting_drain_resume_role;
						const bool wasMidgameStandbyResume =
							!wasAwaitingResume &&
							preStats.role == smash4_online::SpectateRole::kStandby &&
							!preStats.paused_for_congestion &&
							!preStats.draining_post_game;
						if (resp.transport_ok && resp.http_status >= 200 && resp.http_status < 300)
						{
							const bool appliedRole = ApplyRoleReplyJsonLocked(gen, resp.body);
							if (g_spectateUploader.active() &&
							    g_spectateUploader.stats().draining_post_game &&
							    !g_spectateUploader.stats().awaiting_drain_resume_role)
							{
								struct ScopedDrainGuard
								{
									ScopedDrainGuard() noexcept { g_spectateDrainingForStop.store(true, std::memory_order_release); }
									~ScopedDrainGuard() noexcept { g_spectateDrainingForStop.store(false, std::memory_order_release); }
								} drainGuard;
								g_spectateUploader.flush_post_game_drain(SpectateMonotonicNowUs());
							}
							else if (!appliedRole && wasAwaitingResume)
							{
								// Malformed 2xx reply during post-game drain: abort drain cleanly.
								g_spectateUploader.set_role(smash4_online::SpectateRole::kNone);
							}
							else if (wasMidgameStandbyResume &&
							         g_spectateUploader.active() &&
							         g_spectateUploader.stats().role == smash4_online::SpectateRole::kStandby &&
							         !g_spectateUploader.stats().paused_for_congestion &&
							         !g_spectateUploader.stats().draining_post_game)
							{
								// Malformed or still-standby 2xx reply on mid-game /resume: retry with backoff.
								g_spectateUploader.on_resume_failed(SpectateMonotonicNowUs(), /*retryable=*/true);
							}
						}
						else if (wasAwaitingResume)
						{
							// /resume failed (HTTP error or transport failure): abort post-game drain cleanly.
							g_spectateUploader.set_role(smash4_online::SpectateRole::kNone);
						}
						else if (wasMidgameStandbyResume)
						{
							// Mid-game /resume failed (429/5xx/timeout): schedule bounded backoff retry so
							// uploader never permanently wedges in kStandby. Permanent 4xx stops cleanly.
							const bool retryable = !resp.transport_ok || resp.http_status == 429 || resp.http_status >= 500;
							g_spectateUploader.on_resume_failed(SpectateMonotonicNowUs(), retryable);
						}
						g_spectateLastChunksEmitted =
							static_cast<uint32_t>(std::min<uint64_t>(g_spectateUploader.stats().chunks_emitted, UINT32_MAX));
						if (wasAwaitingResume && !g_spectateUploader.stats().awaiting_drain_resume_role)
							resolvedDeferredDrain = true;
					}
				}
				// Dispatch any deferred outbound HTTP strictly AFTER releasing g_spectateUploaderMtx.
				deferred.FlushUnlocked();
			}
			if (resolvedDeferredDrain)
			{
				DeferredStopAfterResume ds{};
				{
					std::lock_guard slk(g_spectateDeferredStopMtx);
					if (g_spectateDeferredStop.armed && g_spectateDeferredStop.gen == gen)
					{
						ds = std::move(g_spectateDeferredStop);
						g_spectateDeferredStop = {};
					}
				}
				if (ds.armed && !g_spectateDrainShutdown.load(std::memory_order_acquire))
				{
					SpectateDrainItem stopItem{};
					stopItem.kind = SpectateDrainKind::kControlStop;
					stopItem.gen = gen;
					stopItem.streamId = std::move(ds.streamId);
					stopItem.streamEpoch = ds.streamEpoch;
					stopItem.url = std::move(ds.url);
					stopItem.bodyJson = std::move(ds.bodyJson);
					stopItem.headers = std::move(ds.headers);
					stopItem.wireByteLen = 0u;
					stopItem.timeoutMs = kSpectateStopHttpTimeoutMs;
					g_spectateLastStopTimeoutMs.store(stopItem.timeoutMs, std::memory_order_release);
					EnqueueSpectateDrainItem(std::move(stopItem));
				}
				PumpSpectateDrainQueue();
			}
		}

		void HandleSpectateChunkHttpResponse(uint64_t gen,
		                                     uint64_t myToken,
		                                     size_t byteLen,
		                                     uint64_t sentWallUs,
		                                     uint64_t sentSchedUs,
		                                     SpectateDrainItem retryItem,
		                                     smash4_online::HttpPostResponse resp)
		{
			if (myToken != 0ull)
			{
				uint64_t expectedTok = myToken;
				g_spectateActiveHttpToken.compare_exchange_strong(
					expectedTok, 0ull, std::memory_order_acq_rel, std::memory_order_acquire);
			}
			const bool ok = (resp.transport_ok && resp.http_status >= 200 && resp.http_status < 300);
			const bool sameGen = (g_spectateGeneration.load(std::memory_order_acquire) == gen);
			const uint64_t wallNowUs = SpectateMonotonicNowUs();
			const uint64_t schedNowUs = std::max(wallNowUs, sentSchedUs);
			// Discard stale-generation replies before mutating unacked_bytes or RTT telemetry,
			// while preserving bounded backed-off retry ONLY for the currently active stream!
			if (sameGen)
			{
				if (byteLen > 0u)
					g_spectateUploader.ack_bytes(byteLen);
				const float rttMs = (wallNowUs > sentWallUs)
					? static_cast<float>(wallNowUs - sentWallUs) / 1000.0f
					: 1.0f;
				smash4_online::SpectateLinkTelemetry tel{};
				g_spectateHttpBackoff.RecordHttpOutcome(ok, rttMs, wallNowUs, tel);
				g_spectateUploader.update_telemetry(tel);
				if (ok && !resp.body.empty())
				{
					ScopedDeferredSpectateHttp deferred(schedNowUs);
					{
						std::lock_guard ulk(g_spectateUploaderMtx);
						ApplyChunkResponseTakeoverLocked(gen, resp.body);
					}
					// Dispatch any deferred outbound HTTP strictly AFTER releasing g_spectateUploaderMtx.
					deferred.FlushUnlocked(schedNowUs);
				}
			}
			if (!ok && !g_spectateDrainShutdown.load(std::memory_order_acquire))
			{
				const bool retryable = !resp.transport_ok || resp.http_status == 429 || resp.http_status >= 500;
				if (retryable && retryItem.retriesLeft > 0u && !retryItem.url.empty())
				{
					const uint32_t shift = std::min<uint32_t>(retryItem.retryCount, 2u);
					++retryItem.retryCount;
					--retryItem.retriesLeft;
					retryItem.wireByteLen = 0u;
					// Honor exponential backoff (1s -> 2s -> 4s) so 429/5xx retries never hammer
					// back-to-back inside the same 1s rate-limit window, and drop stale cross-stream items.
					retryItem.notBeforeUs = schedNowUs + (1'000'000ull << shift);
					(void)EnqueueSpectateRetryItemFrontIfCurrentStream(std::move(retryItem));
				}
				else if (sameGen && retryItem.isFramesChunk && (retryable || resp.http_status == 400))
				{
					// Chunk was permanently lost (retries exhausted) or server reported 400
					// NonContiguousFrame: prepend a resync S4SH so the very next S4SF re-anchors
					// cleanly instead of cascading into a 400 storm for the rest of the game.
					const uint64_t resyncNotBeforeUs = retryable ? (schedNowUs + 1'000'000ull) : 0ull;
					PrependResyncHeaderForDroppedChunk(
						gen,
						retryItem.streamId,
						retryItem.streamEpoch,
						retryItem.url,
						retryItem.slot,
						retryItem.headers,
						resyncNotBeforeUs);
				}
			}
			PumpSpectateDrainQueue(schedNowUs);
		}

		void PumpSpectateDrainQueue(uint64_t nowUs)
		{
			// Iterative trampoline keeps O(1) stack depth when test sinks invoke callbacks
			// synchronously while keeping strictly <= 1 spectate HTTP job in flight in g_httpQueue.
			thread_local bool s_inDrainPump = false;
			if (s_inDrainPump)
				return;
			s_inDrainPump = true;
			struct ResetGuard
			{
				bool& flag;
				~ResetGuard() noexcept { flag = false; }
			} guard{ s_inDrainPump };

			for (;;)
			{
				if (g_spectateDrainShutdown.load(std::memory_order_acquire))
					return;

				SpectateDrainItem item{};
				uint64_t myToken = 0ull;
				uint64_t sentWallUs = 0ull;
				uint64_t sentSchedUs = 0ull;
				{
					std::lock_guard dlk(g_spectateDrainMtx);
					// Discard superseded queued /offer items and stale cross-stream chunks before
					// claiming the 1-in-flight slot, while preserving draining same-stream
					// previous-game chunks and trailing /stop controls.
					const uint64_t curGen = g_spectateGeneration.load(std::memory_order_acquire);
					while (!g_spectateDrainQueue.empty())
					{
						const auto& front = g_spectateDrainQueue.front();
						const bool supersededOffer =
							(front.kind == SpectateDrainKind::kOffer && front.gen != curGen);
						const bool staleStreamItem =
							(front.kind != SpectateDrainKind::kControlStop &&
							 ((front.streamEpoch != 0ull && front.streamEpoch != g_spectateDrainStreamEpoch) ||
							  (!front.streamId.empty() && front.streamId != g_spectateDrainStreamId)));
						if (supersededOffer || staleStreamItem)
						{
							g_spectateDrainQueue.pop_front();
							continue;
						}
						break;
					}
					if (g_spectateDrainQueue.empty())
						return;
					sentWallUs = SpectateMonotonicNowUs();
					sentSchedUs = (nowUs != 0ull) ? std::max(nowUs, sentWallUs) : sentWallUs;
					if (g_spectateDrainQueue.front().notBeforeUs != 0ull &&
					    sentSchedUs < g_spectateDrainQueue.front().notBeforeUs)
						return;
					uint64_t curTok = g_spectateActiveHttpToken.load(std::memory_order_acquire);
					if (curTok != 0ull)
					{
						const uint64_t sinceUs = g_spectateActiveHttpSinceUs.load(std::memory_order_acquire);
						if (sentWallUs <= sinceUs || (sentWallUs - sinceUs) < kSpectateHttpStaleReclaimUs)
							return;
					}
					myToken = g_spectateNextHttpToken.fetch_add(1ull, std::memory_order_acq_rel);
					if (!g_spectateActiveHttpToken.compare_exchange_strong(
							curTok, myToken, std::memory_order_acq_rel, std::memory_order_acquire))
						return;
					g_spectateActiveHttpSinceUs.store(sentWallUs, std::memory_order_release);
					item = std::move(g_spectateDrainQueue.front());
					g_spectateDrainQueue.pop_front();
				}

				const uint64_t itemGen = item.gen;
				const size_t byteLen = item.wireByteLen;
				const SpectateDrainKind itemKind = item.kind;
				const bool parseRoleReply = item.parseRoleReply;
				const uint32_t itemTimeoutMs = item.timeoutMs;
				SpectateDrainItem retryCopy{};
				if (itemKind == SpectateDrainKind::kChunk)
					retryCopy = item;
				DispatchSpectateHttpAsync(
					"POST",
					std::move(item.url),
					std::move(item.bodyJson),
					std::move(item.headers),
					[itemGen, myToken, byteLen, sentWallUs, sentSchedUs, itemKind, parseRoleReply, retryCopy = std::move(retryCopy)](
						smash4_online::HttpPostResponse resp) mutable {
						if (itemKind == SpectateDrainKind::kControlStop)
						{
							uint64_t expectedTok = myToken;
							g_spectateActiveHttpToken.compare_exchange_strong(
								expectedTok, 0ull, std::memory_order_acq_rel, std::memory_order_acquire);
							HandleSpectateRoleReplyHttp(itemGen, /*shouldParse=*/false, std::move(resp));
							PumpSpectateDrainQueue(sentSchedUs);
						}
						else if (itemKind == SpectateDrainKind::kOffer)
						{
							uint64_t expectedTok = myToken;
							g_spectateActiveHttpToken.compare_exchange_strong(
								expectedTok, 0ull, std::memory_order_acq_rel, std::memory_order_acquire);
							HandleSpectateRoleReplyHttp(itemGen, parseRoleReply, std::move(resp));
							PumpSpectateDrainQueue(sentSchedUs);
						}
						else
						{
							HandleSpectateChunkHttpResponse(
								itemGen, myToken, byteLen, sentWallUs, sentSchedUs, std::move(retryCopy), std::move(resp));
						}
					},
					itemTimeoutMs);
			}
		}

		void SendLiveControlLocked(uint64_t gen,
		                           const std::string& baseUrl,
		                           const std::string& streamId,
		                           uint8_t slot,
		                           const std::vector<std::pair<std::string, std::string>>& headers,
		                           const char* endpoint,
		                           std::string_view reason,
		                           bool parseRoleReply)
		{
			if (baseUrl.empty() || streamId.empty())
				return;
			std::string url = baseUrl + "/v1/live/" + Detail::SpectateUrlEncodeQuery(streamId) + "/" + endpoint;
			std::string body = BuildLiveControlJson(slot, reason);
			const bool isStop = (std::string_view(endpoint) == "stop");
			const uint32_t timeoutMs = isStop
				? kSpectateStopHttpTimeoutMs
				: kSpectateChunkHttpTimeoutMs;
			if (isStop)
				g_spectateLastStopTimeoutMs.store(timeoutMs, std::memory_order_release);
			DispatchSpectateHttpOrDefer(
				"POST",
				std::move(url),
				std::move(body),
				headers,
				[gen, parseRoleReply](smash4_online::HttpPostResponse resp) {
					HandleSpectateRoleReplyHttp(gen, parseRoleReply, std::move(resp));
				},
				timeoutMs);
		}
	} // namespace

	std::string EncodeBase64Standard(const uint8_t* data, size_t len)
	{
		static constexpr char kTable[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		if (!data || len == 0u)
			return {};
		std::string out;
		out.reserve(((len + 2u) / 3u) * 4u);
		size_t i = 0u;
		while (i + 3u <= len)
		{
			const uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
			                   (static_cast<uint32_t>(data[i + 1u]) << 8) |
			                   static_cast<uint32_t>(data[i + 2u]);
			out.push_back(kTable[(n >> 18) & 0x3Fu]);
			out.push_back(kTable[(n >> 12) & 0x3Fu]);
			out.push_back(kTable[(n >> 6) & 0x3Fu]);
			out.push_back(kTable[n & 0x3Fu]);
			i += 3u;
		}
		const size_t rem = len - i;
		if (rem == 1u)
		{
			const uint32_t n = static_cast<uint32_t>(data[i]) << 16;
			out.push_back(kTable[(n >> 18) & 0x3Fu]);
			out.push_back(kTable[(n >> 12) & 0x3Fu]);
			out.push_back('=');
			out.push_back('=');
		}
		else if (rem == 2u)
		{
			const uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
			                   (static_cast<uint32_t>(data[i + 1u]) << 8);
			out.push_back(kTable[(n >> 18) & 0x3Fu]);
			out.push_back(kTable[(n >> 12) & 0x3Fu]);
			out.push_back(kTable[(n >> 6) & 0x3Fu]);
			out.push_back('=');
		}
		return out;
	}

	bool DeriveCanonicalLiveOfferIds(std::string_view rawMatchId,
	                                 uint32_t fallbackNumericMatchId,
	                                 uint64_t fallbackSessionSeed,
	                                 std::string_view roomCode,
	                                 std::string& outCanonicalMatchId,
	                                 std::string& outStreamId,
	                                 uint32_t& outNumericMatchId)
	{
		outCanonicalMatchId.clear();
		outStreamId.clear();
		outNumericMatchId = 0u;

		auto tryParseCanonical = [&](std::string_view cand) -> bool {
			const std::string trimmed = Detail::TrimAscii(cand);
			if (trimmed.empty())
				return false;
			std::vector<std::string_view> parts;
			size_t start = 0u;
			while (start <= trimmed.size())
			{
				const size_t pos = trimmed.find('-', start);
				if (pos == std::string::npos)
				{
					parts.emplace_back(trimmed.data() + start, trimmed.size() - start);
					break;
				}
				parts.emplace_back(trimmed.data() + start, pos - start);
				start = pos + 1u;
			}
			std::string_view idTok;
			std::string_view seedTok;
			if (parts.size() == 3u && parts[0] == "m")
			{
				idTok = parts[1];
				seedTok = parts[2];
			}
			else if (parts.size() == 4u && parts[0] == "r" && !parts[1].empty())
			{
				idTok = parts[2];
				seedTok = parts[3];
			}
			else
			{
				return false;
			}
			char* endPtr = nullptr;
			const std::string idStr(idTok);
			const unsigned long parsedId = std::strtoul(idStr.c_str(), &endPtr, 10);
			if (!endPtr || *endPtr != '\0' || parsedId == 0ul || std::to_string(parsedId) != idStr)
				return false;
			if (!IsHex16Lower(seedTok))
				return false;
			outCanonicalMatchId = trimmed;
			outNumericMatchId = static_cast<uint32_t>(parsedId);
			outStreamId = "s4_" + idStr + "_" + std::string(seedTok);
			return true;
		};

		if (tryParseCanonical(rawMatchId))
			return true;

		if (fallbackNumericMatchId > 0u && fallbackSessionSeed != 0ull)
		{
			const std::string idStr = std::to_string(fallbackNumericMatchId);
			const std::string seed16 = FormatHex16Lower(fallbackSessionSeed);
			const std::string cleanCode = Detail::ToUpperAscii(Detail::TrimAscii(roomCode));
			outNumericMatchId = fallbackNumericMatchId;
			outStreamId = "s4_" + idStr + "_" + seed16;
			outCanonicalMatchId = cleanCode.empty()
				? ("m-" + idStr + "-" + seed16)
				: ("r-" + cleanCode + "-" + idStr + "-" + seed16);
			return true;
		}

		outStreamId = SanitizeStreamIdToken(rawMatchId);
		outNumericMatchId = ParseSpectateMatchIdNum(outStreamId);
		return false;
	}

	namespace Detail
	{
		void StartSpectateMatchLocked(const SpectateMatchMeta& meta)
		{
			const std::string effectiveRoomCode = !meta.roomCode.empty()
				? meta.roomCode
				: (g_room.inRoom ? g_room.code : std::string{});

			uint32_t fallbackMatchNum = g_hasStoredAssignment ? g_storedAssignment.match_id : 0u;
			uint64_t fallbackSeed = g_hasStoredAssignment ? g_storedAssignment.effective_session_seed() : 0ull;
			const std::string rawId = !meta.matchId.empty()
				? meta.matchId
				: (g_hasStoredAssignment && !g_storedAssignment.canonical_match_id.empty()
					? g_storedAssignment.canonical_match_id
					: std::string("smash4"));

			std::string nextCanonicalMatchId;
			std::string nextStreamId;
			uint32_t numericMatchId = 0u;
			const bool hasCanonicalId = DeriveCanonicalLiveOfferIds(
				rawId,
				fallbackMatchNum,
				fallbackSeed,
				effectiveRoomCode,
				nextCanonicalMatchId,
				nextStreamId,
				numericMatchId);
			if (!hasCanonicalId && g_hasStoredAssignment && !g_storedAssignment.canonical_match_id.empty())
			{
				(void)DeriveCanonicalLiveOfferIds(
					g_storedAssignment.canonical_match_id,
					fallbackMatchNum,
					fallbackSeed,
					effectiveRoomCode,
					nextCanonicalMatchId,
					nextStreamId,
					numericMatchId);
			}

			const bool switchingStreams = !g_spectateStreamId.empty() && g_spectateStreamId != nextStreamId;
			if (g_spectateUploader.active())
			{
				StopSpectateUploaderLocked(g_replayFramesRecorded, !switchingStreams, /*sendStop=*/switchingStreams);
			}
			else if (switchingStreams && g_spectateOfferSent)
			{
				StopSpectateUploaderLocked(g_replayFramesRecorded, /*completed=*/false, /*sendStop=*/true);
			}
			if (switchingStreams)
			{
				ClearDeferredStopAfterResume(/*flushPendingStop=*/true);
				ClearSpectateDrainQueue(/*flushPendingStop=*/true);
			}

			const uint64_t gen = g_spectateGeneration.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
			g_spectateResyncCountThisGen.store(0u, std::memory_order_release);
			g_spectateDrainShutdown.store(false, std::memory_order_release);
			g_spectateHttpBackoff.Reset();
			g_spectateOfferSent = false;
			g_spectateStopSent.store(false, std::memory_order_release);
			if (switchingStreams)
			{
				g_spectateActiveHttpToken.store(0ull, std::memory_order_release);
				g_spectateActiveHttpSinceUs.store(0ull, std::memory_order_release);
			}
			g_spectateLastChunksEmitted = 0u;
			g_spectateGameNum = std::max<uint32_t>(1u, meta.gameNumber);
			g_spectateCanonicalMatchId = std::move(nextCanonicalMatchId);
			g_spectateStreamId = std::move(nextStreamId);
			uint64_t streamEpochCopy = 0ull;
			{
				std::lock_guard dlk(g_spectateDrainMtx);
				if (switchingStreams || g_spectateDrainStreamId != g_spectateStreamId || g_spectateDrainStreamEpoch == 0ull)
					++g_spectateDrainStreamEpoch;
				g_spectateDrainStreamId = g_spectateStreamId;
				streamEpochCopy = g_spectateDrainStreamEpoch;
			}

			g_spectateLocalSlot = meta.localSlot;
			if (g_hasStoredAssignment && g_storedAssignment.local_slot < wiiunet::kMaxPlayers && meta.localSlot == 0u)
				g_spectateLocalSlot = g_storedAssignment.local_slot;

			g_spectateNumPlayers = meta.setupOpt
				? static_cast<uint8_t>(std::clamp<size_t>(meta.setupOpt->players.size(), 2u, wiiunet::kMaxPlayers))
				: static_cast<uint8_t>(std::clamp<size_t>(meta.players.size(), 2u, wiiunet::kMaxPlayers));

			const bool isTeams = meta.setupOpt
				? ((meta.setupOpt->ruleset_bits & smash4_online::kRuleTeamsOn) != 0u)
				: std::any_of(meta.players.begin(), meta.players.end(),
				              [](const SpectateOfferPlayerMeta& p) { return p.teamId < 4u; });

			const std::string modeStr = meta.mode.empty()
				? ResolveDefaultModeFromStateLocked(isTeams, !effectiveRoomCode.empty())
				: NormalizeOfferMode(meta.mode, !effectiveRoomCode.empty(), isTeams);
			const std::string regionStr = !meta.region.empty() ? meta.region : g_region;
			const std::string manifestHex = !meta.manifestSha256Hex.empty()
				? meta.manifestSha256Hex
				: BytesToHexLower(g_activeManifestSha256.data(), g_activeManifestSha256.size());
			const std::string modKeyStr = !meta.modKey.empty()
				? meta.modKey
				: ActiveModRulesetKeyLocked();

			std::vector<SpectateOfferPlayerMeta> offerPlayers = meta.players;
			if (offerPlayers.empty() && meta.setupOpt)
			{
				for (const auto& mp : meta.setupOpt->players)
				{
					SpectateOfferPlayerMeta op{};
					op.slot = mp.slot;
					op.fighterId = mp.fighter_id;
					op.costumeId = mp.costume_id;
					op.teamId = mp.team_id;
					if (op.slot == g_spectateLocalSlot && !g_userIdentity.uid_str.empty())
					{
						op.uid = g_userIdentity.uid_str;
						op.displayName = g_userIdentity.display_name;
						op.connectCode = g_userIdentity.connect_code;
					}
					offerPlayers.push_back(std::move(op));
				}
			}

			const SpectateChunkSinkFn sinkCopy = g_spectateChunkSink;
			bool hasHttpTestSink = false;
			{
				std::lock_guard slk(g_spectateHttpSinkMtx);
				hasHttpTestSink = static_cast<bool>(g_spectateHttpSinkForTest);
			}

			const std::string baseUrl = ResolveSpectateApiBaseUrlLocked();
			const bool hasAuth = !g_userIdentity.uid_str.empty() && !g_userIdentity.play_key.empty();
			const bool canUseHttpIngest = !baseUrl.empty() && (hasAuth || hasHttpTestSink);
			g_spectateBaseUrl = canUseHttpIngest ? baseUrl : std::string{};
			g_spectatePostHeaders = canUseHttpIngest ? BuildSpectateAuthHeadersLocked(/*isPost=*/true) : std::vector<std::pair<std::string, std::string>>{};

			// Fail-closed: start uploader BEFORE dispatching POST /v1/live/offer whenever either
			// public listing (`listed`) or in-room watching (`roomWatchEnabled`) is enabled so
			// fast/synchronous offer replies are never dropped or overwritten back to kNone, and
			// private rooms (listed=false, roomWatchEnabled=true) still upload chunks cleanly!
			const bool wantLiveStream = meta.listed || meta.roomWatchEnabled;
			const bool wantUpload = wantLiveStream && (canUseHttpIngest || static_cast<bool>(sinkCopy) || g_spectateUploadEnabled);
			if (wantUpload)
			{
				smash4_online::MatchSetupPacket setup{};
				if (meta.setupOpt && meta.setupOpt->players.size() >= 2u)
				{
					setup = *meta.setupOpt;
					if (setup.session_seed == 0ull ||
					    setup.match_seed != smash4_online::derive_match_seed_v1(setup.session_seed, setup.match_index))
					{
						const uint64_t targetSeed = (setup.match_seed != 0ull) ? setup.match_seed : setup.session_seed;
						const uint64_t invSession = (targetSeed != 0ull)
							? Detail::InvertMatchSeedV1(targetSeed, setup.match_index)
							: 0ull;
						if (invSession != 0ull &&
						    smash4_online::derive_match_seed_v1(invSession, setup.match_index) == targetSeed)
						{
							setup.session_seed = invSession;
							setup.match_seed = targetSeed;
						}
						else
						{
							setup.session_seed = (setup.session_seed != 0ull) ? setup.session_seed : 1ull;
							setup.match_seed = smash4_online::derive_match_seed_v1(setup.session_seed, setup.match_index);
						}
					}
				}
				else
				{
					setup.mode = smash4_online::kMatchModeDirect;
					setup.stage_id = 1u;
					setup.stock_count = 2u;
					setup.time_seconds = 360u;
					setup.ruleset_bits = smash4_online::kRuleSkipResults;
					if (isTeams)
						setup.ruleset_bits |= smash4_online::kRuleTeamsOn;
					setup.match_index = g_spectateGameNum;
					setup.set_game_number = static_cast<uint8_t>(
						std::clamp<uint32_t>(g_spectateGameNum, 1u, smash4_online::kMatchSetupMaxSetGameNumber));
					setup.session_seed = (fallbackSeed != 0ull) ? fallbackSeed : 1ull;
					setup.match_seed = smash4_online::derive_match_seed_v1(setup.session_seed, setup.match_index);
					setup.mod_manifest_sha256 = g_activeManifestSha256;
					setup.active_player_mask = static_cast<uint8_t>((1u << g_spectateNumPlayers) - 1u);
					for (uint8_t s = 0u; s < g_spectateNumPlayers; ++s)
					{
						smash4_online::MatchPlayerSetup mp{};
						mp.slot = s;
						mp.pad_type = smash4_online::PadType::kGcc;
						mp.fighter_id = (s < offerPlayers.size() && offerPlayers[s].fighterId != 0u) ? offerPlayers[s].fighterId : 4u;
						mp.costume_id = (s < offerPlayers.size()) ? offerPlayers[s].costumeId : 0u;
						mp.team_id = (s < offerPlayers.size()) ? offerPlayers[s].teamId : smash4_online::kMatchTeamNone;
						setup.players.push_back(mp);
					}
				}

				std::vector<uint8_t> s4msBytes;
				if (smash4_online::encode_match_setup_packet(setup, s4msBytes))
				{
					smash4_online::SpectateStreamHeader hdr{};
					hdr.match_id = (numericMatchId != 0u) ? numericMatchId : ParseSpectateMatchIdNum(g_spectateStreamId);
					hdr.game_number = g_spectateGameNum;
					hdr.game_uid = smash4_online::compute_spectate_game_uid(
						hdr.match_id, setup.session_seed, hdr.game_number, s4msBytes);
					hdr.sim_version = smash4_online::kSm4RepSimVersion;
					hdr.engine_version = smash4_online::kSm4RepEngineVersion;
					hdr.mod_abi_version = smash4_online::kSm4RepModAbiVersion;
					hdr.boot_epoch_ticks = 0ll;
					hdr.match_setup_bytes = std::move(s4msBytes);
					hdr.meta_json = meta.metaJson;

					smash4_online::SpectateUploaderConfig ucfg{};
					// Never hardcode kPrimary for HTTP ingest: wait for /v1/live/offer JSON role reply!
					ucfg.initial_role = sinkCopy ? smash4_online::SpectateRole::kPrimary : smash4_online::SpectateRole::kNone;
					ucfg.num_players = g_spectateNumPlayers;
					ucfg.chunk_frames = smash4_online::kSpectateDefaultChunkFrames;
					ucfg.enable_xor_rle = true;
					ucfg.max_queue_bytes = smash4_online::kSpectateMaxQueueBytes;
					ucfg.max_unacked_bytes = smash4_online::kSpectateMaxUnackedBytes;
					ucfg.ledbat_target_delay_ms = smash4_online::kSpectateLedbatTargetDelayMs;
					ucfg.immediate_rollback_pause_depth = 4u;
					ucfg.immediate_stall_pause_ms = 20u;
					ucfg.futile_pause_ms = smash4_online::kSpectateFutilePauseMs;
					ucfg.clean_resume_ms = smash4_online::kSpectateCleanResumeMs;
					ucfg.ledbat_resume_ms = smash4_online::kSpectateLedbatResumeMs;
					ucfg.max_real_pauses = smash4_online::kSpectateMaxRealPauses;
					ucfg.require_role_reply_on_resume = !sinkCopy;

					const std::string streamIdCopy = g_spectateStreamId;
					const std::string baseUrlCopy = g_spectateBaseUrl;
					const uint8_t localSlotCopy = g_spectateLocalSlot;
					const auto postHeadersCopy = g_spectatePostHeaders;

					smash4_online::SpectateUploaderCallbacks cbs{};
					cbs.on_chunk = [gen, streamEpochCopy, baseUrlCopy, streamIdCopy, localSlotCopy, postHeadersCopy, sinkCopy](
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
						if (baseUrlCopy.empty())
							return false;
						if (g_spectateSuppressHttpOnStop.load(std::memory_order_acquire))
							return false;
						const uint64_t sentWallUs = SpectateMonotonicNowUs();
						const uint64_t sentSchedUs = (tl_deferredSpectateHttp != nullptr && tl_deferredSpectateHttp->nowUs != 0ull)
							? std::max(tl_deferredSpectateHttp->nowUs, sentWallUs)
							: sentWallUs;
						const bool postGameDrain = g_spectateDrainingForStop.load(std::memory_order_acquire) ||
						                           kind == smash4_online::SpectateChunkKind::kEnd;
						const size_t byteLen = chunkBytes.size();
						std::string url = baseUrlCopy + "/v1/live/" + Detail::SpectateUrlEncodeQuery(streamIdCopy) + "/chunk";
						std::string jsonBody = BuildLiveChunkJson(
							localSlotCopy, EncodeBase64Standard(chunkBytes.data(), chunkBytes.size()));

						const bool retryableKind = (kind != smash4_online::SpectateChunkKind::kDigest);
						const bool isFramesChunk = (kind == smash4_online::SpectateChunkKind::kFrames);
						if (postGameDrain)
						{
							// Queue onto dedicated FIFO drain buffer (never flood the 32-item g_httpQueue
							// synchronously); PumpSpectateDrainQueue() dispatches strictly 1 in flight at a time.
							SpectateDrainItem item{};
							item.kind = SpectateDrainKind::kChunk;
							item.gen = gen;
							item.streamId = streamIdCopy;
							item.streamEpoch = streamEpochCopy;
							item.url = std::move(url);
							item.bodyJson = std::move(jsonBody);
							item.headers = postHeadersCopy;
							item.wireByteLen = byteLen;
							item.timeoutMs = kSpectateChunkHttpTimeoutMs;
							item.slot = localSlotCopy;
							item.isFramesChunk = isFramesChunk;
							item.retriesLeft = retryableKind ? kSpectateChunkMaxRetries : 0u;
							EnqueueSpectateDrainItem(std::move(item));
							return true;
						}

						if (HasPendingSpectateDrainItems())
						{
							// Finish draining previous game's trailing S4SF + S4SE (or front retry/resync)
							// strictly before sending the next chunk on the same stream. Defer pumping
							// until g_spectateUploaderMtx is released to preserve lock hierarchy.
							if (tl_deferredSpectateHttp != nullptr)
								tl_deferredSpectateHttp->pumpDrainAfterFlush = true;
							else
								PumpSpectateDrainQueue(sentSchedUs);
							return false;
						}

						if (!g_spectateHttpBackoff.CanDispatch(sentWallUs))
							return false;
						// Strictly <= 1 in-flight async WinHTTP spectate upload via atomic CAS during gameplay.
						uint64_t curTok = g_spectateActiveHttpToken.load(std::memory_order_acquire);
						if (curTok != 0ull)
						{
							const uint64_t sinceUs = g_spectateActiveHttpSinceUs.load(std::memory_order_acquire);
							if (sentWallUs <= sinceUs || (sentWallUs - sinceUs) < kSpectateHttpStaleReclaimUs)
								return false;
						}
						const uint64_t myToken = g_spectateNextHttpToken.fetch_add(1ull, std::memory_order_acq_rel);
						if (!g_spectateActiveHttpToken.compare_exchange_strong(
							curTok, myToken, std::memory_order_acq_rel, std::memory_order_acquire))
							return false;
						g_spectateActiveHttpSinceUs.store(sentWallUs, std::memory_order_release);

						SpectateDrainItem liveRetryItem{};
						liveRetryItem.kind = SpectateDrainKind::kChunk;
						liveRetryItem.gen = gen;
						liveRetryItem.streamId = streamIdCopy;
						liveRetryItem.streamEpoch = streamEpochCopy;
						liveRetryItem.url = url;
						liveRetryItem.bodyJson = jsonBody;
						liveRetryItem.headers = postHeadersCopy;
						liveRetryItem.wireByteLen = 0u;
						liveRetryItem.timeoutMs = kSpectateChunkHttpTimeoutMs;
						liveRetryItem.slot = localSlotCopy;
						liveRetryItem.isFramesChunk = isFramesChunk;
						liveRetryItem.retriesLeft = retryableKind ? kSpectateChunkMaxRetries : 0u;

						DispatchSpectateHttpOrDefer(
							"POST",
							std::move(url),
							std::move(jsonBody),
							postHeadersCopy,
							[gen, myToken, byteLen, sentWallUs, sentSchedUs, liveRetryItem = std::move(liveRetryItem)](
								smash4_online::HttpPostResponse resp) mutable {
								HandleSpectateChunkHttpResponse(
									gen, myToken, byteLen, sentWallUs, sentSchedUs, std::move(liveRetryItem), std::move(resp));
							},
							kSpectateChunkHttpTimeoutMs);
						return true;
					};

					cbs.on_control = [gen, baseUrlCopy, streamIdCopy, localSlotCopy, postHeadersCopy, sinkCopy](
						smash4_online::SpectateControlEvent evt,
						smash4_online::SpectatePauseReason reason) {
						if (sinkCopy || baseUrlCopy.empty())
							return;
						if (g_spectateSuppressHttpOnStop.load(std::memory_order_acquire) ||
						    g_spectateDrainShutdown.load(std::memory_order_acquire))
							return;
						switch (evt)
						{
						case smash4_online::SpectateControlEvent::kPause:
							SendLiveControlLocked(
								gen, baseUrlCopy, streamIdCopy, localSlotCopy, postHeadersCopy,
								"pause", smash4_online::spectate_pause_reason_name(reason), /*parseRoleReply=*/false);
							break;
						case smash4_online::SpectateControlEvent::kResume:
							SendLiveControlLocked(
								gen, baseUrlCopy, streamIdCopy, localSlotCopy, postHeadersCopy,
								"resume", "clean", /*parseRoleReply=*/true);
							break;
						case smash4_online::SpectateControlEvent::kStop:
							if (!g_spectateStopSent.exchange(true, std::memory_order_acq_rel))
							{
								SendLiveControlLocked(
									gen, baseUrlCopy, streamIdCopy, localSlotCopy, postHeadersCopy,
									"stop", smash4_online::spectate_pause_reason_name(reason), /*parseRoleReply=*/false);
							}
							break;
						default:
							break;
						}
					};

					{
						std::lock_guard ulk(g_spectateUploaderMtx);
						(void)g_spectateUploader.start(ucfg, hdr, std::move(cbs), SpectateMonotonicNowUs());
					}
				}
			}

			// Always announce POST /v1/live/offer when authenticated on an online match, even when
			// meta.listed == false, so accounts + mm immediately record explicit_opt_out = true for
			// unanimous privacy across 2P, 3P Rooms, and 4P 2v2 Doubles!
			// Dispatched strictly AFTER g_spectateUploader.start() so fast/synchronous role replies
			// immediately arm the active uploader.
			const bool wantOfferHttp = canUseHttpIngest && !sinkCopy &&
				(!g_spectateCanonicalMatchId.empty() || hasHttpTestSink);
			if (wantOfferHttp)
			{
				const std::string offerUrl = g_spectateBaseUrl + "/v1/live/offer";
				const std::string offerBody = BuildLiveOfferJson(
					meta,
					g_spectateCanonicalMatchId,
					g_spectateStreamId,
					numericMatchId,
					g_spectateLocalSlot,
					modeStr,
					regionStr,
					manifestHex,
					modKeyStr,
					meta.modLabel,
					effectiveRoomCode,
					offerPlayers);
				const bool parseRoleNow = wantLiveStream;
				// Both public listed streams and private roomWatchEnabled streams participate in
				// live streaming (role replies + clean /stop); full opt-out offers
				// (listed=false && roomWatchEnabled=false) only record explicit opt-out on mm.
				g_spectateOfferSent = parseRoleNow;
				const bool deferOfferBehindDrain = !switchingStreams &&
					(HasPendingSpectateDrainItems() ||
					 g_spectateActiveHttpToken.load(std::memory_order_acquire) != 0ull);
				if (deferOfferBehindDrain)
				{
					// Same-stream Game 2+ offer MUST trail Game 1's draining S4SF/S4SE strictly
					// in FIFO wire order so mm transitions Playing -> Between before returning fromFrame=0.
					SpectateDrainItem offerItem{};
					offerItem.kind = SpectateDrainKind::kOffer;
					offerItem.gen = gen;
					offerItem.streamId = g_spectateStreamId;
					offerItem.streamEpoch = streamEpochCopy;
					offerItem.url = offerUrl;
					offerItem.bodyJson = offerBody;
					offerItem.headers = g_spectatePostHeaders;
					offerItem.wireByteLen = 0u;
					offerItem.timeoutMs = kSpectateChunkHttpTimeoutMs;
					offerItem.parseRoleReply = parseRoleNow;
					EnqueueSpectateDrainItem(std::move(offerItem));
					PumpSpectateDrainQueue();
				}
				else
				{
					DispatchSpectateHttpAsync(
						"POST",
						offerUrl,
						offerBody,
						g_spectatePostHeaders,
						[gen, parseRoleNow](smash4_online::HttpPostResponse resp) {
							HandleSpectateRoleReplyHttp(gen, parseRoleNow, std::move(resp));
						});
				}
			}
		}

		void StartSpectateUploaderLocked(const std::string& matchId,
		                                 uint32_t game,
		                                 bool listed,
		                                 const smash4_online::MatchSetupPacket* setupOpt,
		                                 const std::string& metaJson)
		{
			if (g_offlineOnlyLaunch || g_trainingModpackLaunch ||
			    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			{
				return;
			}
			SpectateMatchMeta meta{};
			meta.matchId = matchId;
			meta.gameNumber = game;
			meta.listed = listed;
			meta.setupOpt = setupOpt;
			meta.metaJson = metaJson;
			StartSpectateMatchLocked(meta);
		}

		void SpectateRecordLegacy4pFrameLocked(uint32_t frame,
		                                       const std::array<wiiunet::smash4::Smash4Pad, 4>& pads,
		                                       uint32_t checksum)
		{
			if (!g_spectateUploader.active())
				return;
			(void)g_spectateUploader.OnConfirmedReplayFrame(
				static_cast<int32_t>(frame),
				pads,
				0ull,
				checksum,
				checksum != 0u,
				g_spectateNumPlayers);
		}

		void SpectatePumpOnceLocked(uint64_t nowUs)
		{
			const uint64_t effNowUs = (nowUs != 0ull) ? nowUs : SpectateMonotonicNowUs();
			PumpSpectateDrainQueue(effNowUs);
			if (!g_spectateUploader.active())
				return;
			if (g_transport.IsConnected())
			{
				const auto hud = g_transport.BuildNetHudMetrics();
				smash4_online::SpectateLinkTelemetry tel{};
				g_spectateHttpBackoff.ObserveTransportMetrics(
					effNowUs,
					hud.avgPingMs,
					hud.simFrame,
					hud.rollbacksTriggered,
					hud.rollbackFramesTotal,
					hud.maxRollbackDepth,
					hud.stallMs,
					tel);
				g_spectateUploader.update_telemetry(tel);
			}
			else
			{
				smash4_online::SpectateLinkTelemetry tel{};
				if (g_spectateHttpBackoff.ExpireStaleIngestRttIfNeeded(effNowUs, tel))
					g_spectateUploader.update_telemetry(tel);
			}
			ScopedDeferredSpectateHttp deferred(effNowUs);
			{
				std::lock_guard ulk(g_spectateUploaderMtx);
				g_spectateUploader.pump_once(effNowUs);
				g_spectateLastChunksEmitted =
					static_cast<uint32_t>(std::min<uint64_t>(g_spectateUploader.stats().chunks_emitted, UINT32_MAX));
			}
			deferred.FlushUnlocked(effNowUs);
		}

		void StopSpectateUploaderLocked(uint32_t finalFrame, bool completed, bool sendStop, bool forShutdown)
		{
			if (forShutdown)
			{
				g_spectateDrainShutdown.store(true, std::memory_order_release);
				ClearDeferredStopAfterResume(/*flushPendingStop=*/sendStop);
				ClearSpectateDrainQueue(/*flushPendingStop=*/sendStop);
				std::lock_guard dlk(g_spectateDrainMtx);
				g_spectateDrainStreamId.clear();
				++g_spectateDrainStreamEpoch;
			}
			bool awaitingResumeRole = false;
			ScopedDeferredSpectateHttp deferred;
			{
				std::lock_guard ulk(g_spectateUploaderMtx);
				if (g_spectateUploader.active())
				{
					const uint64_t pushedFrames = g_spectateUploader.stats().frames_pushed;
					const uint32_t effectiveFinalFrame = (finalFrame > 0u)
						? finalFrame
						: static_cast<uint32_t>(std::min<uint64_t>(pushedFrames, UINT32_MAX));
					smash4_online::ReplayEndSummary summary{};
					summary.final_frame = effectiveFinalFrame;
					summary.end_flags = completed
						? smash4_online::kReplayEndFlagCompleted
						: smash4_online::kReplayEndFlagAborted;
					if (completed && !forShutdown)
					{
						struct ScopedDrainGuard
						{
							ScopedDrainGuard() noexcept { g_spectateDrainingForStop.store(true, std::memory_order_release); }
							~ScopedDrainGuard() noexcept { g_spectateDrainingForStop.store(false, std::memory_order_release); }
						} drainGuard;
						const uint64_t nowUs = SpectateMonotonicNowUs();
						g_spectateUploader.begin_post_game_drain(summary, nowUs);
						if (!g_spectateUploader.stats().awaiting_drain_resume_role)
							g_spectateUploader.flush_post_game_drain(nowUs);
					}
					else
					{
						struct ScopedSuppressGuard
						{
							bool suppressHttp;
							explicit ScopedSuppressGuard(bool suppress) noexcept : suppressHttp(suppress)
							{
								if (suppressHttp)
									g_spectateSuppressHttpOnStop.store(true, std::memory_order_release);
							}
							~ScopedSuppressGuard() noexcept
							{
								if (suppressHttp)
									g_spectateSuppressHttpOnStop.store(false, std::memory_order_release);
							}
						} suppressGuard(forShutdown);
						g_spectateUploader.stop(completed ? &summary : nullptr, SpectateMonotonicNowUs());
					}
					g_spectateLastChunksEmitted =
						static_cast<uint32_t>(std::min<uint64_t>(g_spectateUploader.stats().chunks_emitted, UINT32_MAX));
					awaitingResumeRole = g_spectateUploader.active() &&
					                     g_spectateUploader.stats().awaiting_drain_resume_role;
				}
			}

			// Arm g_spectateDeferredStop STRICTLY BEFORE deferred.FlushUnlocked() so a synchronous
			// or concurrently-completing /resume reply can NEVER miss the armed flag and orphan /stop.
			bool armedDeferredStop = false;
			uint64_t armedDeferredStopGen = 0ull;
			if (sendStop && completed && !forShutdown && awaitingResumeRole)
			{
				if (g_spectateOfferSent && !g_spectateBaseUrl.empty() && !g_spectateStreamId.empty() &&
				    !g_spectateStopSent.exchange(true, std::memory_order_acq_rel))
				{
					const uint64_t gen = g_spectateGeneration.load(std::memory_order_acquire);
					uint64_t streamEpoch = 0ull;
					{
						std::lock_guard dlk(g_spectateDrainMtx);
						streamEpoch = g_spectateDrainStreamEpoch;
					}
					{
						std::lock_guard slk(g_spectateDeferredStopMtx);
						g_spectateDeferredStop.armed = true;
						g_spectateDeferredStop.gen = gen;
						g_spectateDeferredStop.streamId = g_spectateStreamId;
						g_spectateDeferredStop.streamEpoch = streamEpoch;
						g_spectateDeferredStop.url = g_spectateBaseUrl + "/v1/live/" +
							Detail::SpectateUrlEncodeQuery(g_spectateStreamId) + "/stop";
						g_spectateDeferredStop.bodyJson = BuildLiveControlJson(g_spectateLocalSlot, "set ended");
						g_spectateDeferredStop.headers = g_spectatePostHeaders;
					}
					armedDeferredStop = true;
					armedDeferredStopGen = gen;
				}
				g_spectateOfferSent = false;
			}

			// Dispatch any deferred /resume or chunk HTTP calls strictly AFTER releasing
			// g_spectateUploaderMtx (and AFTER arming g_spectateDeferredStop above).
			deferred.FlushUnlocked();

			if (armedDeferredStop)
			{
				// Handshake closeout: if a previously-in-flight /resume resolved on g_httpWorker
				// before we armed g_spectateDeferredStop, reclaim it here and enqueue POST /stop
				// behind any already-flushed drain chunks.
				bool stillAwaitingResumeRole = false;
				{
					std::lock_guard ulk(g_spectateUploaderMtx);
					stillAwaitingResumeRole = g_spectateUploader.active() &&
					                          g_spectateUploader.stats().awaiting_drain_resume_role;
				}
				if (!stillAwaitingResumeRole)
				{
					DeferredStopAfterResume ds{};
					{
						std::lock_guard slk(g_spectateDeferredStopMtx);
						if (g_spectateDeferredStop.armed && g_spectateDeferredStop.gen == armedDeferredStopGen)
						{
							ds = std::move(g_spectateDeferredStop);
							g_spectateDeferredStop = {};
						}
					}
					if (ds.armed && !g_spectateDrainShutdown.load(std::memory_order_acquire))
					{
						SpectateDrainItem stopItem{};
						stopItem.kind = SpectateDrainKind::kControlStop;
						stopItem.gen = armedDeferredStopGen;
						stopItem.streamId = std::move(ds.streamId);
						stopItem.streamEpoch = ds.streamEpoch;
						stopItem.url = std::move(ds.url);
						stopItem.bodyJson = std::move(ds.bodyJson);
						stopItem.headers = std::move(ds.headers);
						stopItem.wireByteLen = 0u;
						stopItem.timeoutMs = kSpectateStopHttpTimeoutMs;
						g_spectateLastStopTimeoutMs.store(stopItem.timeoutMs, std::memory_order_release);
						EnqueueSpectateDrainItem(std::move(stopItem));
					}
				}
			}
			else if (sendStop)
			{
				if (forShutdown || !completed)
				{
					ClearDeferredStopAfterResume(/*flushPendingStop=*/true);
					ClearSpectateDrainQueue(/*flushPendingStop=*/true);
					std::lock_guard dlk(g_spectateDrainMtx);
					g_spectateDrainStreamId.clear();
					++g_spectateDrainStreamEpoch;
				}
				if (g_spectateOfferSent && !g_spectateBaseUrl.empty() && !g_spectateStreamId.empty() &&
				    !g_spectateStopSent.exchange(true, std::memory_order_acq_rel))
				{
					const uint64_t gen = g_spectateGeneration.load(std::memory_order_acquire);
					if (forShutdown || !completed)
					{
						SendLiveControlLocked(
							gen,
							g_spectateBaseUrl,
							g_spectateStreamId,
							g_spectateLocalSlot,
							g_spectatePostHeaders,
							"stop",
							completed ? "set ended" : "aborted",
							/*parseRoleReply=*/false);
					}
					else if (HasPendingSpectateDrainItems() ||
					         g_spectateActiveHttpToken.load(std::memory_order_acquire) != 0ull)
					{
						uint64_t streamEpoch = 0ull;
						{
							std::lock_guard dlk(g_spectateDrainMtx);
							streamEpoch = g_spectateDrainStreamEpoch;
						}
						SpectateDrainItem stopItem{};
						stopItem.kind = SpectateDrainKind::kControlStop;
						stopItem.gen = gen;
						stopItem.streamId = g_spectateStreamId;
						stopItem.streamEpoch = streamEpoch;
						stopItem.url = g_spectateBaseUrl + "/v1/live/" +
							Detail::SpectateUrlEncodeQuery(g_spectateStreamId) + "/stop";
						stopItem.bodyJson = BuildLiveControlJson(g_spectateLocalSlot, "set ended");
						stopItem.headers = g_spectatePostHeaders;
						stopItem.wireByteLen = 0u;
						stopItem.timeoutMs = kSpectateStopHttpTimeoutMs;
						g_spectateLastStopTimeoutMs.store(stopItem.timeoutMs, std::memory_order_release);
						EnqueueSpectateDrainItem(std::move(stopItem));
					}
					else
					{
						SendLiveControlLocked(
							gen,
							g_spectateBaseUrl,
							g_spectateStreamId,
							g_spectateLocalSlot,
							g_spectatePostHeaders,
							"stop",
							"set ended",
							/*parseRoleReply=*/false);
					}
				}
				g_spectateOfferSent = false;
			}
			if (!forShutdown)
				PumpSpectateDrainQueue();
		}

		void ResetSpectateStateLocked()
		{
			// Called strictly AFTER StopHttpWorker() in Shutdown(): NEVER enqueue HTTP requests
			// here (sendStop=false, forShutdown=true) so g_httpWorker is never respawned unjoined.
			g_spectateGeneration.fetch_add(1ull, std::memory_order_acq_rel);
			StopSpectateUploaderLocked(g_replayFramesRecorded, false, /*sendStop=*/false, /*forShutdown=*/true);
			ClearDeferredStopAfterResume(/*flushPendingStop=*/false);
			g_spectateWatching = false;
			g_spectateUploadEnabled = false;
			g_spectateStreamId.clear();
			g_spectateCanonicalMatchId.clear();
			g_spectateBaseUrl.clear();
			g_spectatePostHeaders.clear();
			g_spectateLocalSlot = 0u;
			g_spectateGameNum = 1u;
			g_spectateNumPlayers = 2u;
			g_spectateLastChunksEmitted = 0u;
			g_spectateOfferSent = false;
			g_spectateStopSent.store(false, std::memory_order_release);
			g_spectateActiveHttpToken.store(0ull, std::memory_order_release);
			g_spectateActiveHttpSinceUs.store(0ull, std::memory_order_release);
			g_spectateChunkSink = nullptr;
			g_spectateHttpBackoff.Reset();
			g_spectateResyncCountThisGen.store(0u, std::memory_order_release);
			ClearSpectateDrainQueue(/*flushPendingStop=*/false);
			{
				std::lock_guard dlk(g_spectateDrainMtx);
				g_spectateDrainStreamId.clear();
				++g_spectateDrainStreamEpoch;
			}
			g_spectateDrainShutdown.store(false, std::memory_order_release);
		}

		bool IsSpectateUploaderActiveLocked() noexcept
		{
			return g_spectateUploader.active();
		}

		uint32_t GetSpectateChunksEmittedLocked() noexcept
		{
			std::lock_guard ulk(g_spectateUploaderMtx);
			const uint64_t liveChunks = g_spectateUploader.active()
				? g_spectateUploader.stats().chunks_emitted
				: static_cast<uint64_t>(g_spectateLastChunksEmitted);
			return static_cast<uint32_t>(std::min<uint64_t>(liveChunks, UINT32_MAX));
		}

		uint32_t GetLastSpectateStopTimeoutMsForTest() noexcept
		{
			return g_spectateLastStopTimeoutMs.load(std::memory_order_acquire);
		}

		void ResetLastSpectateStopTimeoutMsForTest() noexcept
		{
			g_spectateLastStopTimeoutMs.store(0u, std::memory_order_release);
		}
	} // namespace Detail

	void SpectateBeginMatch(const SpectateMatchMeta& meta)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::StartSpectateMatchLocked(meta);
	}

	bool SpectatePushConfirmedFrame(int32_t frame,
	                                uint8_t portsMask,
	                                const std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers>& pads,
	                                uint8_t numPlayers,
	                                uint32_t gameplayCrc32) noexcept
	{
		if (!g_spectateUploader.active())
			return false;
		// Pack active slots densely in ascending portsMask bit order (0..denseCount-1) so
		// sparse Room slots (e.g. slots 0 & 2) and 5P-8P matches align 1:1 with S4MS players[].
		std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> slots{};
		uint8_t denseIdx = 0u;
		for (size_t i = 0u; i < wiiunet::kMaxPlayers; ++i)
		{
			if ((portsMask & static_cast<uint8_t>(1u << i)) != 0u)
			{
				slots[denseIdx].pad = pads[i];
				slots[denseIdx].input_flags = smash4_online::kReplayInputFlagConnected;
				++denseIdx;
			}
		}
		const uint8_t effPlayers = (denseIdx >= 2u)
			? denseIdx
			: static_cast<uint8_t>(std::clamp<uint8_t>(numPlayers, 2u, wiiunet::kMaxPlayers));
		return g_spectateUploader.push_confirmed_frame(
			frame, slots, effPlayers, 0ull, gameplayCrc32, gameplayCrc32 != 0u);
	}

	void SpectateBeginGame(const std::string& matchId, uint32_t game, bool listed)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::StartSpectateUploaderLocked(matchId, game, listed, nullptr, {});
	}

	void SpectateEndGame()
	{
		std::lock_guard lk(Detail::g_mtx);
		// Flush S4SE without POST /stop so mm transitions cleanly to Between for Game 2+.
		// Set teardown (NotifyMatchSessionEnded / CancelSearch / RoomLeave / Shutdown / Abort) sends /stop.
		Detail::StopSpectateUploaderLocked(Detail::g_replayFramesRecorded, /*completed=*/true, /*sendStop=*/false);
	}

	void SpectateAbortWatch()
	{
		std::lock_guard lk(Detail::g_mtx);
		g_spectateWatching = false;
		Detail::StopSpectateUploaderLocked(Detail::g_replayFramesRecorded, /*completed=*/false, /*sendStop=*/true);
	}

	BrawlOnlineCore::SpectateStatus GetSpectateStatus()
	{
		std::lock_guard lk(Detail::g_mtx);
		BrawlOnlineCore::SpectateStatus st{};
		st.watching = g_spectateWatching;
		st.uploading = g_spectateUploader.active();
		if (st.uploading)
		{
			std::lock_guard ulk(g_spectateUploaderMtx);
			const auto stats = g_spectateUploader.stats();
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
		g_spectateChunkSink = std::move(sink);
	}

	void SetSpectateUploadEnabled(bool enabled)
	{
		std::lock_guard lk(Detail::g_mtx);
		g_spectateUploadEnabled = enabled;
	}

	void SpectatePumpOnce(uint64_t nowUs)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::SpectatePumpOnceLocked(nowUs);
	}

	smash4_online::SpectateUploaderStats GetSpectateUploaderStats()
	{
		std::lock_guard ulk(g_spectateUploaderMtx);
		return g_spectateUploader.stats();
	}

	void SetSpectateHttpSinkForTest(SpectateHttpSinkFn sink)
	{
		std::lock_guard lk(g_spectateHttpSinkMtx);
		g_spectateHttpSinkForTest = std::move(sink);
	}

	void SpectateObserveTransportMetricsForTest(uint64_t nowUs,
	                                            float peerRttMs,
	                                            uint64_t simFrame,
	                                            uint64_t rollbacksTriggered,
	                                            uint64_t rollbackFramesTotal,
	                                            uint64_t maxRollbackDepth,
	                                            uint64_t stallMs,
	                                            smash4_online::SpectateLinkTelemetry* outTelemetry)
	{
		smash4_online::SpectateLinkTelemetry tel{};
		g_spectateHttpBackoff.ObserveTransportMetrics(
			nowUs, peerRttMs, simFrame, rollbacksTriggered, rollbackFramesTotal, maxRollbackDepth, stallMs, tel);
		g_spectateUploader.update_telemetry(tel);
		if (outTelemetry)
			*outTelemetry = tel;
	}

	bool RequestCleanClose()
	{
		std::function<void()> cb;
		{
			std::lock_guard lk(Detail::g_mtx);
			cb = Detail::g_cleanCloseCallback;
		}
		if (!cb)
			return false;
		cb();
		return true;
	}
} // namespace ForGloryOnline::CoreBackend
