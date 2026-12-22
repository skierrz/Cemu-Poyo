// Thin Cemu-Poyo adapter mounting shared libs/smash4_online/ behind OnlinePlugin::IPlugin
// and routing 4Glory rollback transport through libwiiunet (SM4R relay + 4glory-jit crossplay).
// Zero edits to Poyo JIT, RollbackCow, Cafe OS HLE, IOSU, or Bella's BrawlOnline plugin.

#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/RollbackNet.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"

#include "smash4_online/adapters/engine_adapter_contract.h"
#include "smash4_online/host.h"
#include "smash4_online/online_session.h"
#include "wiiunet/smash4/hpad_policy.h"

#include <imgui.h>
#include <picojson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#endif

namespace ForGloryOnline
{
	namespace
	{
		constexpr uint32_t kScratchPoolBase = 0x01810000u;
		constexpr uint32_t kScratchPoolEnd = 0x01840000u; // 192 KiB inside CoW-excluded CODE_CAVE
		constexpr size_t kMaxHookSlots = 256u;

		const char* LookupEnv4Glory(const char* suffix) noexcept
		{
			if (!suffix || !suffix[0])
				return nullptr;
			std::string k1 = std::string("FORGLORY_") + suffix;
			if (const char* v = std::getenv(k1.c_str()); v && v[0])
				return v;
			std::string k2 = std::string("SM4SHNET_") + suffix;
			if (const char* v = std::getenv(k2.c_str()); v && v[0])
				return v;
			return nullptr;
		}

		bool ParseHexSha256(std::string_view hex, std::array<uint8_t, 32>& out) noexcept
		{
			if (hex.size() != 64u)
				return false;
			auto hexNib = [](char c) noexcept -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
				if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
				return -1;
			};
			for (size_t i = 0; i < 32u; ++i)
			{
				const int hi = hexNib(hex[i * 2u]);
				const int lo = hexNib(hex[i * 2u + 1u]);
				if (hi < 0 || lo < 0)
					return false;
				out[i] = static_cast<uint8_t>((hi << 4) | lo);
			}
			return true;
		}

		uint8_t ClampRetailTriggerByte(uint8_t raw) noexcept
		{
			const int v = static_cast<int>(raw);
			if (v <= wiiunet::smash4::kTriggerDeadzone)
				return 0u;
			return static_cast<uint8_t>(std::min(v - wiiunet::smash4::kTriggerDeadzone, wiiunet::smash4::kTriggerMax));
		}

		wiiunet::smash4::Smash4Pad GcPadToSmash4Pad(const GameCube::PadStatus& gc) noexcept
		{
			wiiunet::smash4::Smash4Pad out{};
			if (!gc.IsConnected())
				return out;
			Rollback::PadInput p{};
			p.hasRawGC = true;
			p.rawGC = gc;
			const auto blob = Rollback::PackPadInputToWiiuNetBlob(p, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
			std::memcpy(&out, blob.data.data(), sizeof(out));
			return out;
		}

		// ---- Hardened Async WinHTTP POST (System32 only, redirects disabled, zero token logging) ----
		smash4_online::HttpPostResponse ExecuteHttpsPostBlocking(const smash4_online::HttpPostRequest& req)
		{
			smash4_online::HttpPostResponse resp{};
			if (!smash4_online::is_allowed_https_endpoint(req.url))
			{
				resp.error = "disallowed endpoint scheme/host";
				return resp;
			}
#ifdef _WIN32
			const bool isHttps = (req.url.rfind("https://", 0) == 0);
			const std::string_view rest = std::string_view(req.url).substr(isHttps ? 8u : 7u);
			const size_t slash = rest.find('/');
			const std::string_view authority = (slash == std::string_view::npos) ? rest : rest.substr(0u, slash);
			const std::string path = (slash == std::string_view::npos) ? std::string("/") : std::string(rest.substr(slash));
			std::string host;
			uint16_t port = isHttps ? 443u : 80u;
			if (!authority.empty() && authority.front() == '[')
			{
				const size_t close = authority.find(']');
				if (close == std::string_view::npos)
				{
					resp.error = "malformed IPv6 host";
					return resp;
				}
				host = std::string(authority.substr(1u, close - 1u));
				if (close + 1u < authority.size() && authority[close + 1u] == ':')
					port = static_cast<uint16_t>(std::strtoul(std::string(authority.substr(close + 2u)).c_str(), nullptr, 10));
			}
			else
			{
				const size_t colon = authority.rfind(':');
				if (colon != std::string_view::npos)
				{
					host = std::string(authority.substr(0u, colon));
					port = static_cast<uint16_t>(std::strtoul(std::string(authority.substr(colon + 1u)).c_str(), nullptr, 10));
				}
				else
				{
					host = std::string(authority);
				}
			}

			HMODULE hMod = ::LoadLibraryExA("winhttp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!hMod)
			{
				resp.error = "winhttp unavailable";
				return resp;
			}
			using FnOpen = HINTERNET(WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
			using FnConnect = HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
			using FnOpenReq = HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
			using FnSendReq = BOOL(WINAPI*)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
			using FnRecvResp = BOOL(WINAPI*)(HINTERNET, LPVOID);
			using FnQueryHeaders = BOOL(WINAPI*)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
			using FnQueryAvail = BOOL(WINAPI*)(HINTERNET, LPDWORD);
			using FnReadData = BOOL(WINAPI*)(HINTERNET, LPVOID, DWORD, LPDWORD);
			using FnSetTimeouts = BOOL(WINAPI*)(HINTERNET, int, int, int, int);
			using FnSetOption = BOOL(WINAPI*)(HINTERNET, DWORD, LPVOID, DWORD);
			using FnClose = BOOL(WINAPI*)(HINTERNET);

			auto pOpen = reinterpret_cast<FnOpen>(::GetProcAddress(hMod, "WinHttpOpen"));
			auto pConnect = reinterpret_cast<FnConnect>(::GetProcAddress(hMod, "WinHttpConnect"));
			auto pOpenReq = reinterpret_cast<FnOpenReq>(::GetProcAddress(hMod, "WinHttpOpenRequest"));
			auto pSendReq = reinterpret_cast<FnSendReq>(::GetProcAddress(hMod, "WinHttpSendRequest"));
			auto pRecvResp = reinterpret_cast<FnRecvResp>(::GetProcAddress(hMod, "WinHttpReceiveResponse"));
			auto pQueryHeaders = reinterpret_cast<FnQueryHeaders>(::GetProcAddress(hMod, "WinHttpQueryHeaders"));
			auto pQueryAvail = reinterpret_cast<FnQueryAvail>(::GetProcAddress(hMod, "WinHttpQueryDataAvailable"));
			auto pReadData = reinterpret_cast<FnReadData>(::GetProcAddress(hMod, "WinHttpReadData"));
			auto pSetTimeouts = reinterpret_cast<FnSetTimeouts>(::GetProcAddress(hMod, "WinHttpSetTimeouts"));
			auto pSetOption = reinterpret_cast<FnSetOption>(::GetProcAddress(hMod, "WinHttpSetOption"));
			auto pClose = reinterpret_cast<FnClose>(::GetProcAddress(hMod, "WinHttpCloseHandle"));

			if (!pOpen || !pConnect || !pOpenReq || !pSendReq || !pRecvResp || !pQueryHeaders || !pClose)
			{
				::FreeLibrary(hMod);
				resp.error = "winhttp entrypoints missing";
				return resp;
			}
			auto toWide = [](const std::string& s) {
				std::wstring w;
				w.reserve(s.size());
				for (unsigned char c : s)
					w.push_back(static_cast<wchar_t>(c));
				return w;
			};

			HINTERNET hSession = pOpen(L"4Glory-CemuPoyo/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
				WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
			if (hSession)
			{
				const int tMs = static_cast<int>(std::clamp<uint32_t>(req.timeout_ms, 200u, 15000u));
				if (pSetTimeouts)
					pSetTimeouts(hSession, tMs, tMs, tMs, tMs);
				HINTERNET hConn = pConnect(hSession, toWide(host).c_str(), port, 0);
				if (hConn)
				{
					const DWORD flags = isHttps ? WINHTTP_FLAG_SECURE : 0u;
					HINTERNET hReq = pOpenReq(hConn, L"POST", toWide(path).c_str(), nullptr,
						WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
					if (hReq)
					{
						if (pSetOption)
						{
							DWORD disableRedirects = WINHTTP_DISABLE_REDIRECTS;
							pSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedirects, sizeof(disableRedirects));
						}
						std::wstring hdrs = L"Content-Type: application/json\r\n";
						if (!req.bearer_token.empty())
							hdrs += L"Authorization: Bearer " + toWide(req.bearer_token) + L"\r\n";
						if (pSendReq(hReq, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
							const_cast<char*>(req.json_body.data()), static_cast<DWORD>(req.json_body.size()),
							static_cast<DWORD>(req.json_body.size()), 0) &&
							pRecvResp(hReq, nullptr))
						{
							DWORD code = 0;
							DWORD sz = sizeof(code);
							if (pQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
								WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX))
							{
								resp.transport_ok = true;
								resp.http_status = static_cast<int>(code);
							}
							if (pQueryAvail && pReadData)
							{
								DWORD avail = 0;
								while (resp.body.size() < 65536u && pQueryAvail(hReq, &avail) && avail > 0)
								{
									const DWORD chunk = std::min<DWORD>(avail, static_cast<DWORD>(65536u - resp.body.size()));
									const size_t oldSz = resp.body.size();
									resp.body.resize(oldSz + chunk);
									DWORD got = 0;
									if (!pReadData(hReq, resp.body.data() + oldSz, chunk, &got) || got == 0)
									{
										resp.body.resize(oldSz);
										break;
									}
									resp.body.resize(oldSz + got);
								}
							}
						}
						pClose(hReq);
					}
					pClose(hConn);
				}
				pClose(hSession);
			}
			::FreeLibrary(hMod);
#else
			resp.error = "async https unsupported on this platform";
#endif
			return resp;
		}

		// ---- Thin Rollback::ITransportAdapter backed by libwiiunet (SM4R relay + crossplay) ----
		class WiiuNetTransportBridge final : public Rollback::ITransportAdapter
		{
		public:
			bool ConfigureHandover(const smash4_online::MatchHandoverPlan& plan, std::string* errOut)
			{
				std::lock_guard lk(m_mtx);
				m_cfg = Rollback::WiiuNetConfig{};
				m_cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				m_cfg.sessionId = (plan.match_id != 0u) ? plan.match_id : 1u;
				m_cfg.localSlot = static_cast<int>(plan.local_slot);
				m_cfg.numPlayers = std::clamp<int>(plan.num_players, 2, wiiunet::kMaxPlayers);
				m_cfg.localDelay = std::clamp<int>(plan.input_delay, 0, 9);
				m_cfg.maxRollback = std::clamp<int>(plan.max_rollback, 1, 12);
				m_cfg.gcMode = true;
				m_cfg.localSessionSeed = plan.session_seed;
				m_cfg.explicitSessionSeed = (plan.session_seed != 0u);
				m_cfg.contentManifestHash = plan.manifest_sha256;
				m_gcSlotMask = static_cast<uint8_t>((1u << m_cfg.numPlayers) - 1u);
				m_activeSlotMask = m_gcSlotMask;
				m_remoteName.clear();
				m_remoteCode.clear();

				for (const auto& peer : plan.peers)
				{
					if (peer.is_local)
						continue;
					if (m_remoteName.empty())
					{
						m_remoteName = peer.display_name;
						m_remoteCode = peer.connect_code;
					}
					if (!peer.relay_host.empty() && peer.relay_port != 0u && m_cfg.relayHost.empty())
					{
						m_cfg.relayHost = peer.relay_host;
						m_cfg.relayPort = peer.relay_port;
						m_cfg.relayToken = peer.relay_token;
						m_cfg.relayRoomId = m_cfg.sessionId;
					}
					if (!plan.relay_only && !peer.direct_host.empty() && peer.direct_port != 0u)
					{
						wiiunet::PeerEndpoint ep{};
						ep.slot = static_cast<int>(peer.slot);
						ep.host = peer.direct_host;
						ep.port = peer.direct_port;
						m_cfg.peers.push_back(std::move(ep));
					}
				}
				if (m_cfg.peers.empty() && m_cfg.relayHost.empty())
				{
					if (errOut)
						*errOut = "handover plan has no direct or relay peer endpoint";
					return false;
				}
				m_configured.store(true, std::memory_order_release);
				return true;
			}

			bool ConnectPreMatch(uint64_t timeoutMs)
			{
				Rollback::WiiuNetConfig cfgCopy{};
				{
					std::lock_guard lk(m_mtx);
					if (!m_configured.load(std::memory_order_acquire))
						return false;
					cfgCopy = m_cfg;
					cfgCopy.handshakeTimeoutMs = static_cast<uint32_t>(std::clamp<uint64_t>(timeoutMs, 1000u, 30000u));
				}
				std::string err;
				if (!m_adapter.Start(cfgCopy, err))
				{
					cemuLog_log(LogType::Force, "[ForGlory] WiiuNet Start failed: {}", err);
					return false;
				}
				m_gcLocalPort = nsyshid::GameCubeAdapterDevice::DetectFirstConnectedPhysicalPort();
				return true;
			}

			void DisconnectHandover()
			{
				m_configured.store(false, std::memory_order_release);
				m_adapter.Shutdown();
			}

			bool ResetForNextMatch(uint32_t nextMatchIndex, uint64_t nextMatchSeed, bool isSaltyRunback)
			{
				return m_adapter.ResetForNextMatchPreserveTransport(nextMatchIndex, nextMatchSeed, isSaltyRunback);
			}

			bool SendSetupAction(uint8_t kind, uint8_t targetSlot, std::span<const uint8_t> payload, uint32_t matchIndex)
			{
				return m_adapter.SendGameSetupAction(kind, targetSlot, payload, matchIndex, Rollback::WiiuNetAdapter::NowUs());
			}

			size_t DrainSetupActions(std::vector<smash4_online::ReceivedSetupAction>& out)
			{
				std::vector<Rollback::ReceivedSetupAction> raw;
				const size_t n = m_adapter.DrainReceivedSetupActions(raw);
				for (const auto& a : raw)
				{
					smash4_online::ReceivedSetupAction dst{};
					dst.from_slot = a.fromSlot;
					dst.action_kind = a.actionKind;
					dst.target_slot = a.targetSlot;
					dst.match_index = a.matchIndex;
					dst.payload.assign(a.payload.data(), a.payload.data() + a.payloadLen);
					out.push_back(std::move(dst));
				}
				return n;
			}

			bool GetConfirmedButtons(int32_t frame, std::array<uint16_t, 8>& outButtons) const noexcept
			{
				return m_adapter.GetConfirmedFrameButtons(frame, outButtons);
			}

			float PeerRttMs() const noexcept
			{
				const auto st = m_adapter.SessionStats();
				for (int i = 0; i < wiiunet::kMaxPlayers; ++i)
				{
					if (i != m_cfg.localSlot && st.peers[i].connected)
						return st.peers[i].rtt_ms;
				}
				return 0.0f;
			}

			uint32_t RecentRollbackDepth() const noexcept
			{
				return static_cast<uint32_t>(m_adapter.SessionStats().max_rollback_depth);
			}

			// ---- Rollback::ITransportAdapter ----
			bool IsConfigured() const override { return m_configured.load(std::memory_order_acquire); }
			bool IsConnected() const override { return m_adapter.IsConnected(); }
			bool HasPeerDisconnected() const override { return m_adapter.IsDisconnected(); }
			int LocalPlayer() const override { return m_cfg.localSlot; }
			int NumPlayers() const override { return m_cfg.numPlayers; }
			uint8_t ActiveSlotMask() const override { return m_activeSlotMask; }
			bool IsGCMode() const override { return m_cfg.gcMode; }
			uint8_t GcSlotMask() const override { return m_gcSlotMask; }
			uint32_t GcLocalPort() const override { return m_gcLocalPort; }
			int InputDelay() const override { return m_cfg.localDelay; }
			void SetInputDelay(int delay) override { m_cfg.localDelay = std::clamp(delay, 0, 9); }
			int32_t CurrentFrame() const override { return m_adapter.CurrentFrame(); }
			int32_t ConfirmedFrame() const override { return m_adapter.ConfirmedFrame(); }
			uint64_t SessionRtc() const override { return 1767225600ULL; }

			bool StartSession(uint64_t /*localRamHash*/, uint64_t /*localThrHash*/, uint64_t timeoutMs) override
			{
				if (m_adapter.IsConnected())
				{
					m_adapter.PreparePreservedTransportForFrame0();
					return true;
				}
				return ConnectPreMatch(timeoutMs);
			}

			void StopSession(bool preserveTransport) override
			{
				if (!preserveTransport)
				{
					m_configured.store(false, std::memory_order_release);
					m_adapter.Shutdown();
				}
			}

			void PollNetwork() override
			{
				if (m_adapter.IsConnected())
					m_adapter.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
			}

			bool StepSession(
				const Rollback::PadInput& localInput,
				const std::function<void(int32_t frame, uint32_t* checksumOut)>& /*onSave*/,
				const std::function<bool(int32_t frame)>& onLoad,
				std::vector<Rollback::GekkoAdvanceOp>& outOps) override
			{
				outOps.clear();
				m_scratchOps.clear();
				if (!m_adapter.StepSession(localInput, Rollback::WiiuNetAdapter::NowUs(), onLoad, m_scratchOps, true))
					return false;
				outOps.reserve(m_scratchOps.size());
				for (const auto& wop : m_scratchOps)
				{
					Rollback::GekkoAdvanceOp op{};
					op.frame = wop.frame;
					op.rollingBack = wop.rollingBack;
					op.saveAfter = wop.saveAfter;
					op.saveFrame = wop.saveFrame;
					op.checksumOut = nullptr;
					op.numPlayers = wop.numPlayers;
					op.activeSlotMask = wop.activeSlotMask;
					for (int s = 0; s < Rollback::kMaxNetPlayers; ++s)
					{
						op.inputs[s] = wop.inputs[s];
						op.gcInputs[s] = wop.gcInputs[s];
					}
					outOps.push_back(op);
				}
				return !outOps.empty();
			}

			void PaceAndSampleSubframe(uint64_t nextInputFrame,
			                           const std::function<Rollback::PadInput(double phase)>& sampleLocal) override
			{
				m_adapter.PaceAndSampleSubframe(static_cast<int32_t>(nextInputFrame), sampleLocal);
			}

			void OnFrameChecksum(int32_t frame, uint64_t ramHash, uint32_t gameplayCrc) override
			{
				if (m_adapter.IsConnected())
					m_adapter.SubmitFrameChecksum(frame, ramHash, gameplayCrc, Rollback::WiiuNetAdapter::NowUs());
			}

			Rollback::NetHudMetrics BuildNetHudMetrics() const override
			{
				Rollback::NetHudMetrics m{};
				const auto st = m_adapter.AdapterStats();
				m.connected = m_adapter.IsConnected();
				m.peerDisconnected = m_adapter.IsDisconnected();
				m.localSlot = m_cfg.localSlot;
				m.remoteName = m_remoteName;
				m.remoteCode = m_remoteCode;
				m.avgPingMs = static_cast<int>(std::lround(PeerRttMs()));
				m.maxRollbackDepth = st.maxRollbackDepth;
				m.rollbacksTriggered = st.rollbacksTriggered;
				m.inputDelay = m_cfg.localDelay;
				m.desyncs = st.desyncsDetected;
				m.simFrame = static_cast<uint64_t>(std::max<int32_t>(0, m_adapter.CurrentFrame()));
				return m;
			}

			Rollback::NetStats Stats() const override
			{
				const auto st = m_adapter.AdapterStats();
				Rollback::NetStats ns{};
				ns.framesSimulated = st.framesSimulated;
				ns.rollbacksTriggered = st.rollbacksTriggered;
				ns.rollbackFramesTotal = st.rollbackFramesTotal;
				ns.maxRollbackDepth = st.maxRollbackDepth;
				ns.stallWaits = st.stallWaits;
				ns.packetsSent = st.packetsSent;
				ns.packetsReceived = st.packetsReceived;
				ns.suggestionsSent = st.suggestionsSent;
				ns.suggestionsReceived = st.suggestionsReceived;
				ns.desyncsDetected = st.desyncsDetected;
				return ns;
			}

			void Shutdown() override { DisconnectHandover(); }

		private:
			mutable std::mutex m_mtx;
			std::atomic<bool> m_configured{ false };
			Rollback::WiiuNetConfig m_cfg{};
			Rollback::WiiuNetAdapter m_adapter;
			std::vector<Rollback::WiiuNetAdvanceOp> m_scratchOps;
			uint8_t m_activeSlotMask = 0x03u;
			uint8_t m_gcSlotMask = 0x03u;
			uint32_t m_gcLocalPort = 0u;
			std::string m_remoteName;
			std::string m_remoteCode;
		};

		// ---- CemuPoyoSmash4Host : smash4_online::ISmash4Host ----
		class CemuPoyoSmash4Host final
			: public smash4_online::ISmash4Host
			, public smash4_online::IGuestMemHost
			, public smash4_online::IHookHost
			, public smash4_online::IVfsHost
			, public smash4_online::IOverlayHost
			, public smash4_online::INetHost
			, public smash4_online::IRollbackHost
		{
		public:
			explicit CemuPoyoSmash4Host(WiiuNetTransportBridge& transport)
				: m_transport(transport)
				, m_manifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256)
			{
				if (const char* hex = LookupEnv4Glory("MANIFEST_SHA256"))
					ParseHexSha256(hex, m_manifestSha256);
				m_nonVanillaMod = smash4_online::derive_non_vanilla_mod_active(m_manifestSha256);
			}

			// ---- ISmash4Host ----
			smash4_online::EngineKind engine_kind() const noexcept override { return smash4_online::EngineKind::kCemuPoyo; }
			const char* engine_name() const noexcept override { return "cemu-poyo"; }
			smash4_online::IGuestMemHost& mem() noexcept override { return *this; }
			smash4_online::IHookHost& hooks() noexcept override { return *this; }
			smash4_online::IVfsHost& vfs() noexcept override { return *this; }
			smash4_online::IOverlayHost& overlay() noexcept override { return *this; }
			smash4_online::INetHost& net() noexcept override { return *this; }
			smash4_online::IRollbackHost& rollback() noexcept override { return *this; }
			const char* get_env_4glory(const char* suffix) const noexcept override { return LookupEnv4Glory(suffix); }
			void log(smash4_online::LogLevel /*level*/, std::string_view tag, std::string_view msg) const noexcept override
			{
				cemuLog_log(LogType::Force, "[4Glory:{}] {}", tag, msg);
			}

			// ---- IGuestMemHost ----
			uint8_t* raw_base() noexcept override { return memory_base; }
			bool is_accessible(uint32_t va, size_t size) const noexcept override
			{
				if (va == 0u || size == 0u || size > 0x10000000u)
					return false;
				return memory_isAddressRangeAccessible(va, static_cast<uint32_t>(size));
			}
			bool read_bytes(uint32_t va, void* dst, size_t size) const noexcept override
			{
				if (!dst || !is_accessible(va, size))
					return false;
				std::memcpy(dst, memory_getPointerFromVirtualOffset(va), size);
				return true;
			}
			bool write_bytes(uint32_t va, const void* src, size_t size) noexcept override
			{
				if (!src || !is_accessible(va, size))
					return false;
				uint8_t* ptr = memory_getPointerFromVirtualOffset(va);
				Rollback::EnsureWritable(ptr, size);
				std::memcpy(ptr, src, size);
				return true;
			}
			void mark_dirty(uint32_t va, size_t size) noexcept override
			{
				if (va >= kScratchPoolBase && va < kScratchPoolEnd)
					return;
				if (is_accessible(va, size))
					Rollback::EnsureWritable(memory_getPointerFromVirtualOffset(va), size);
			}
			uint32_t alloc_scratch(uint32_t size, uint32_t align) noexcept override
			{
				if (size == 0u)
					return 0u;
				if (align < 1u || (align & (align - 1u)) != 0u)
					align = 64u;
				std::lock_guard lk(m_scratchMtx);
				const uint32_t aligned = (m_scratchCursor + align - 1u) & ~(align - 1u);
				if (aligned < kScratchPoolBase || aligned > kScratchPoolEnd || size > (kScratchPoolEnd - aligned))
					return 0u;
				if (!memory_isAddressRangeAccessible(aligned, size))
					return 0u;
				uint8_t* ptr = memory_getPointerFromVirtualOffset(aligned);
				Rollback::EnsureWritable(ptr, size);
				std::memset(ptr, 0, size);
				m_scratchCursor = aligned + size;
				return aligned;
			}
			void reset_scratch() noexcept
			{
				std::lock_guard lk(m_scratchMtx);
				m_scratchCursor = kScratchPoolBase;
			}

			// ---- IHookHost ----
			bool verify_sig4(uint32_t va, const std::array<uint32_t, 4>& expected_be) const noexcept override
			{
				return PoyoBridge::VerifyGuestSig4(va, expected_be);
			}
			uint64_t title_id() const noexcept override { return CafeSystem::GetForegroundTitleId(); }
			uint32_t rpx_hash() const noexcept override { return CafeSystem::GetRPXHashUpdated(); }
			uint32_t module_crc32() const noexcept override { return smash4_online::kSmash4UsaV304ModuleCrc; }
			bool requires_guest_nex_bypass() const noexcept override { return true; }

			bool register_hook(uint32_t va, smash4_online::GuestHookFn fn, void* user, uint32_t flags) noexcept override
			{
				if (va == 0u || fn == nullptr)
					return false;
				if ((flags & smash4_online::kHookFlagLeaf) != 0u &&
				    (flags & (smash4_online::kHookFlagCallsGuest | smash4_online::kHookFlagAroundOriginal)) != 0u)
					return false;
				const bool isLeaf = ((flags & smash4_online::kHookFlagLeaf) != 0u);
				std::lock_guard lk(m_hookMtx);
				HookEntry* target = nullptr;
				for (auto& e : m_hookTable)
				{
					if (e.va == va)
					{
						target = &e;
						break;
					}
					if (e.va == 0u && target == nullptr)
						target = &e;
				}
				if (!target)
					return false;
				target->va = va;
				target->fn = fn;
				target->user = user;
				return PoyoBridge::RegisterGuestHook(va, &HookTrampoline, target, isLeaf);
			}

			void unregister_hook(uint32_t va) noexcept override
			{
				if (va == 0u)
					return;
				PoyoBridge::UnregisterGuestHook(va);
				std::lock_guard lk(m_hookMtx);
				for (auto& e : m_hookTable)
				{
					if (e.va == va)
					{
						e = HookEntry{};
						break;
					}
				}
			}

			smash4_online::GuestCallResult call_guest(smash4_online::GuestCallContext& ctx,
			                                          uint32_t target_pc,
			                                          const smash4_online::GuestCallArgs& args) noexcept override
			{
				smash4_online::GuestCallResult out{};
				if (!ctx.opaque_engine || target_pc == 0u)
					return out;
				auto& poyoCtx = *static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine);
				const auto r = PoyoBridge::CallGuestFull(poyoCtx, target_pc,
					args.gpr.data(), args.gpr_count, args.fpr.data(), args.fpr_count);
				out.r3 = r.r3;
				out.r4 = r.r4;
				out.f1 = r.f1;
				return out;
			}

			void call_original(smash4_online::GuestCallContext& ctx) noexcept override
			{
				if (!ctx.opaque_engine)
					return;
				auto& poyoCtx = *static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine);
				PoyoBridge::CallOriginal(poyoCtx);
			}

			// ---- IVfsHost ----
			bool read_whole(std::string_view vfs_path, std::vector<uint8_t>& out, size_t max_bytes) const override
			{
				out.clear();
				const std::string p(vfs_path);
				sint32 status = FSC_STATUS_UNDEFINED;
				FSCVirtualFile* f = fsc_open(p.c_str(), FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION, &status);
				if (!f || status != FSC_STATUS_OK)
				{
					if (f) fsc_close(f);
					return false;
				}
				const uint32_t fsz = fsc_getFileSize(f);
				if (fsz == 0u || static_cast<size_t>(fsz) > max_bytes)
				{
					fsc_close(f);
					return false;
				}
				out.resize(fsz);
				const uint32_t got = fsc_readFile(f, out.data(), fsz);
				fsc_close(f);
				if (got < fsz)
				{
					out.clear();
					return false;
				}
				return true;
			}

			bool read_slice(std::string_view vfs_path, uint64_t offset, uint32_t size, std::vector<uint8_t>& out) const override
			{
				out.clear();
				if (size == 0u || size > (16u << 20))
					return false;
				const std::string p(vfs_path);
				sint32 status = FSC_STATUS_UNDEFINED;
				FSCVirtualFile* f = fsc_open(p.c_str(), FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION, &status);
				if (!f || status != FSC_STATUS_OK)
				{
					if (f) fsc_close(f);
					return false;
				}
				f->fscSetSeek(offset);
				out.assign(size, 0u);
				const uint32_t got = fsc_readFile(f, out.data(), size);
				fsc_close(f);
				if (got < size)
				{
					out.clear();
					return false;
				}
				return true;
			}

			bool detile_gx2_surface(const smash4_online::Gx2DetileParams& params,
			                        const uint8_t* tiled_data, size_t tiled_bytes,
			                        uint8_t* out_linear, size_t out_linear_bytes) const noexcept override
			{
				if (!tiled_data || !out_linear || params.width_elems == 0u || params.height_elems == 0u || params.bpp == 0u || (params.bpp & 7u) != 0u)
					return false;
				const auto hwTileMode = static_cast<Latte::E_HWTILEMODE>(params.tile_mode);
				if (!LatteAddrLib::IsValidHWTileMode(hwTileMode))
					return false;
				const size_t elemBytes = params.bpp / 8u;
				const size_t neededOut = static_cast<size_t>(params.width_elems) * static_cast<size_t>(params.height_elems) * elemBytes;
				if (out_linear_bytes < neededOut || tiled_bytes < neededOut)
					return false;
				const uint32_t effPitch = std::max(params.pitch_elems, params.width_elems);
				const uint32_t effHeight = std::max(params.aligned_height_elems, params.height_elems);
				const uint32_t pipeSwizzle = (params.swizzle >> 8) & 1u;
				const uint32_t bankSwizzle = (params.swizzle >> 9) & 3u;

				if (hwTileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 ||
				    hwTileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THICK)
				{
					for (uint32_t y = 0u; y < params.height_elems; ++y)
					{
						for (uint32_t x = 0u; x < params.width_elems; ++x)
						{
							const uint32_t srcOff = LatteAddrLib::ComputeSurfaceAddrFromCoordMicroTiled(
								x, y, 0u, params.bpp, effPitch, effHeight, hwTileMode, false);
							const size_t dstOff = (static_cast<size_t>(y) * params.width_elems + x) * elemBytes;
							if (static_cast<size_t>(srcOff) + elemBytes <= tiled_bytes)
								std::memcpy(out_linear + dstOff, tiled_data + srcOff, elemBytes);
						}
					}
					return true;
				}

				LatteAddrLib::CachedSurfaceAddrInfo info{};
				LatteAddrLib::SetupCachedSurfaceAddrInfo(
					&info, 0u, 0u, params.bpp, effPitch, effHeight, 1u, 1u, hwTileMode, 0, pipeSwizzle, bankSwizzle);
				for (uint32_t y = 0u; y < params.height_elems; ++y)
				{
					for (uint32_t x = 0u; x < params.width_elems; ++x)
					{
						const uint32_t srcOff = LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached(x, y, &info);
						const size_t dstOff = (static_cast<size_t>(y) * params.width_elems + x) * elemBytes;
						if (static_cast<size_t>(srcOff) + elemBytes <= tiled_bytes)
							std::memcpy(out_linear + dstOff, tiled_data + srcOff, elemBytes);
					}
				}
				return true;
			}

			std::filesystem::path online_dir() const override
			{
				if (const char* envDir = LookupEnv4Glory("ONLINE_DIR"))
					return std::filesystem::path(envDir);
				if (const auto cliDir = LaunchSettings::GetBrawlOnlineDir(); cliDir.has_value())
					return *cliDir;
				return ActiveSettings::GetUserDataPath("4glory/online");
			}
			std::filesystem::path replay_dir() const override
			{
				if (const char* envDir = LookupEnv4Glory("REPLAY_DIR"))
					return std::filesystem::path(envDir);
				return ActiveSettings::GetUserDataPath("4glory/replays");
			}
			std::filesystem::path font_assets_dir() const override
			{
				return ActiveSettings::GetUserDataPath("4glory/fonts");
			}

			// ---- IOverlayHost ----
			smash4_online::OverlayTextureId create_rgba_texture(uint32_t width, uint32_t height,
			                                                    const uint8_t* straight_rgba8) override
			{
				if (!g_renderer || !straight_rgba8 || width == 0u || height == 0u)
					return nullptr;
				const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
				std::vector<uint8> rgba(straight_rgba8, straight_rgba8 + bytes);
				return reinterpret_cast<smash4_online::OverlayTextureId>(
					g_renderer->GenerateTextureRGBA(rgba, Vector2i{ static_cast<int>(width), static_cast<int>(height) }));
			}

			void destroy_texture(smash4_online::OverlayTextureId tex) override
			{
				if (!tex || !g_renderer)
					return;
				g_renderer->DeleteTexture(reinterpret_cast<ImTextureID>(tex));
			}

			// ---- INetHost ----
			uint64_t monotonic_now_ms() const noexcept override
			{
				using namespace std::chrono;
				return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
			}
			std::array<uint8_t, 32> active_manifest_sha256() const noexcept override { return m_manifestSha256; }
			bool is_non_vanilla_mod_active() const noexcept override { return m_nonVanillaMod; }

			bool configure_handover(const smash4_online::MatchHandoverPlan& plan, std::string* err_out) override
			{
				return m_transport.ConfigureHandover(plan, err_out);
			}
			bool connect_handover_pre_match(uint64_t timeout_ms) override { return m_transport.ConnectPreMatch(timeout_ms); }
			void disconnect_handover() override { m_transport.DisconnectHandover(); }
			bool has_active_handover() const noexcept override { return m_transport.IsConfigured(); }
			bool is_transport_connected() const noexcept override { return m_transport.IsConnected(); }
			bool is_peer_disconnected() const noexcept override { return m_transport.HasPeerDisconnected(); }
			void poll_transport_only() override { m_transport.PollNetwork(); }

			bool send_setup_action(uint8_t action_kind, uint8_t target_slot,
			                       std::span<const uint8_t> payload, uint32_t match_index) override
			{
				return m_transport.SendSetupAction(action_kind, target_slot, payload, match_index);
			}
			size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>& out) override
			{
				return m_transport.DrainSetupActions(out);
			}

			void post_json_https_async(smash4_online::HttpPostRequest req,
			                           std::function<void(smash4_online::HttpPostResponse)> on_done) override
			{
				std::thread([r = std::move(req), cb = std::move(on_done)]() {
					const auto resp = ExecuteHttpsPostBlocking(r);
					if (cb)
						cb(resp);
				}).detach();
			}

			// ---- IRollbackHost ----
			bool capture_base_snapshot(int32_t core_index) override { return Rollback::CaptureBaseSnapshot(core_index); }
			bool has_base_snapshot() const noexcept override { return Rollback::HasBaseSnapshot(); }
			void clear_base_snapshot() override { Rollback::ClearBaseSnapshot(); }
			bool restore_base_snapshot(int32_t& core_index) override { return Rollback::RestoreBaseSnapshot(core_index); }

			bool engage_match_rollback(int32_t core_index, const smash4_online::RollbackMatchConfig& cfg) override
			{
				return Rollback::EngageGameplayMatchRollback(core_index, cfg.start_net_session);
			}
			void disengage_match_rollback(bool preserve_transport, bool /*is_salty_runback*/) override
			{
				Rollback::DisengageGameplayMatchRollback(preserve_transport);
			}
			bool reset_for_next_match_in_set(uint32_t next_match_index, uint64_t next_match_seed, bool is_salty_runback) override
			{
				return m_transport.ResetForNextMatch(next_match_index, next_match_seed, is_salty_runback);
			}

			bool is_rollback_active() const noexcept override { return Rollback::IsActive(); }
			bool is_resimulating() const noexcept override { return Rollback::IsResimulating(); }
			int32_t current_sim_frame() const noexcept override { return static_cast<int32_t>(Rollback::GetSimFrame()); }
			int32_t confirmed_sim_frame() const noexcept override { return Rollback::GetConfirmedNetFrame(); }
			uint64_t boot_swap_count() const noexcept override { return Rollback::GetBootSwapCount(); }
			float peer_rtt_ms() const noexcept override { return m_transport.PeerRttMs(); }
			uint32_t recent_rollback_depth() const noexcept override { return m_transport.RecentRollbackDepth(); }
			int effective_input_delay() const noexcept override { return Rollback::GetEffectiveInputDelay(); }
			void set_user_input_delay(int delay_frames) noexcept override { Rollback::SetUserInputDelay(delay_frames); }

			bool get_confirmed_buttons(int32_t frame, std::array<uint16_t, 8>& out_buttons) const noexcept override
			{
				return m_transport.GetConfirmedButtons(frame, out_buttons);
			}
			void record_confirmed_digest(int32_t /*frame*/, uint64_t /*timebase*/,
			                             const wiiunet::smash4::CrossplayDigestV2& /*digest*/) noexcept override {}

			void rebase_deterministic_timebase(uint64_t canonical_ticks) noexcept override
			{
				Rollback::RebaseDeterministicTimebase(canonical_ticks);
			}
			void set_online_start_strip(bool strip) noexcept override
			{
				m_stripOnlineStart.store(strip, std::memory_order_release);
			}
			bool strip_online_start() const noexcept { return m_stripOnlineStart.load(std::memory_order_acquire); }

			uint16_t poll_local_hpad_buttons() const noexcept override
			{
				GameCube::PadStatus pad{};
				const uint32_t port = active_local_gc_port();
				if (nsyshid::GameCubeAdapterDevice::SampleLocalHostPad(port, pad, true) && pad.IsConnected())
					return static_cast<uint16_t>(pad.buttons & GameCube::BTN_MASK);
				return 0u;
			}
			void set_popup_input_drain_active(bool draining) noexcept override
			{
				m_popupDraining.store(draining, std::memory_order_release);
			}
			smash4_online::LocalPadSource active_local_pad_source() const noexcept override
			{
				return nsyshid::GameCubeAdapterDevice::IsEmulationEnabled()
					? smash4_online::LocalPadSource::kGameCube
					: smash4_online::LocalPadSource::kVpad;
			}
			uint32_t active_local_gc_port() const noexcept override
			{
				return std::clamp<uint32_t>(nsyshid::GameCubeAdapterDevice::DetectFirstConnectedPhysicalPort(), 0u, 3u);
			}

		private:
			struct HookEntry
			{
				uint32_t va = 0u;
				smash4_online::GuestHookFn fn = nullptr;
				void* user = nullptr;
			};

			static double ReadFprPs0Bridge(const smash4_online::GuestCallContext& ctx, uint32_t reg) noexcept
			{
				if (!ctx.opaque_engine)
					return 0.0;
				return PoyoBridge::ReadGuestFprPs0(*static_cast<const PoyoBridge::GuestHookContext*>(ctx.opaque_engine), reg);
			}

			static void WriteFprPs0Bridge(smash4_online::GuestCallContext& ctx, uint32_t reg, double val) noexcept
			{
				if (!ctx.opaque_engine)
					return;
				PoyoBridge::WriteGuestFprPs0(*static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine), reg, val);
			}

			static PoyoBridge::GuestHookAction HookTrampoline(PoyoBridge::GuestHookContext& poyoCtx, void* user) noexcept
			{
				auto* entry = static_cast<HookEntry*>(user);
				if (!entry || !entry->fn)
					return PoyoBridge::GuestHookAction::RunOriginal;
				smash4_online::GuestCallContext ctx{};
				ctx.hooked_pc = entry->va;
				ctx.gpr = poyoCtx.gpr;
				ctx.lr = poyoCtx.lr;
				ctx.pc = poyoCtx.pc;
				ctx.core_id = poyoCtx.coreId;
				ctx.opaque_engine = &poyoCtx;
				ctx.read_f_ps0 = &ReadFprPs0Bridge;
				ctx.write_f_ps0 = &WriteFprPs0Bridge;
				switch (entry->fn(ctx, entry->user))
				{
				case smash4_online::HookAction::kReturn:
					return PoyoBridge::GuestHookAction::Return;
				case smash4_online::HookAction::kContinueAt:
					return PoyoBridge::GuestHookAction::ContinueAt;
				case smash4_online::HookAction::kRunOriginal:
				default:
					return PoyoBridge::GuestHookAction::RunOriginal;
				}
			}

			WiiuNetTransportBridge& m_transport;
			std::mutex m_scratchMtx;
			uint32_t m_scratchCursor = kScratchPoolBase;
			std::mutex m_hookMtx;
			std::array<HookEntry, kMaxHookSlots> m_hookTable{};
			std::array<uint8_t, 32> m_manifestSha256{};
			bool m_nonVanillaMod = false;
			std::atomic<bool> m_stripOnlineStart{ false };
			std::atomic<bool> m_popupDraining{ false };
		};

		// ---- Thin OnlinePlugin::IPlugin Wrapper ----
		class ForGloryOnlinePluginImpl final : public OnlinePlugin::IPlugin
		{
		public:
			ForGloryOnlinePluginImpl()
				: m_host(m_transport)
				, m_session(m_host)
			{
				if (const char* noRumble = LookupEnv4Glory("NO_RUMBLE"))
				{
					const bool optIn = (std::strcmp(noRumble, "0") == 0 ||
					                    std::strcmp(noRumble, "false") == 0 ||
					                    std::strcmp(noRumble, "off") == 0);
					m_rumbleDisabled = !optIn;
				}
				if (const char* trigFix = LookupEnv4Glory("GC_TRIGGER_FIX"))
				{
					const bool req = (trigFix[0] != '0' && std::strcmp(trigFix, "false") != 0 && std::strcmp(trigFix, "off") != 0);
					m_session.set_gc_trigger_fix_requested(req);
				}
				const auto gcPol = m_session.active_gc_trigger_fix_policy();
				Rollback::SetLocalGcTriggerFixPolicy(gcPol.effective_enabled, gcPol.threshold);
			}

			void OnTitleLoaded() override
			{
				m_armed = false;
				m_host.reset_scratch();
				if (CafeSystem::GetForegroundTitleId() != smash4_online::kSmash4UsaTitleId ||
				    CafeSystem::GetRPXHashUpdated() != smash4_online::kSmash4UsaV304RpxHash)
				{
					return;
				}
				const auto validation = smash4_online::adapters::validate_host_adapter_contract(m_host);
				if (!validation.ok)
				{
					cemuLog_log(LogType::Force, "[ForGlory] Host adapter contract check failed ({} error(s))", validation.errors.size());
					for (const auto& e : validation.errors)
						cemuLog_log(LogType::Force, "[ForGlory]   - {}", e);
					return;
				}
				const auto gcPol = m_session.active_gc_trigger_fix_policy();
				Rollback::SetLocalGcTriggerFixPolicy(gcPol.effective_enabled, gcPol.threshold);
				Rollback::SetTransportAdapter(&m_transport);
				m_session.set_replay_recording_enabled(true);
				m_armed = m_session.on_title_loaded();
				cemuLog_log(LogType::Force, "[ForGlory] Mounted shared libs/smash4_online (armed={}, hooks={}/{}, resimOpt={})",
					m_armed ? 1 : 0,
					m_session.last_hook_report().installed,
					m_session.last_hook_report().total_specs,
					RollbackGameOpt::GetActiveOptLevel());
			}

			void OnFrameBoundary(int32_t& coreIndex) override
			{
				if (m_armed)
					m_session.on_frame(coreIndex);
			}

			void Shutdown() override
			{
				if (m_armed)
					m_session.shutdown();
				m_armed = false;
				Rollback::SetTransportAdapter(nullptr);
				m_transport.Shutdown();
			}

			bool IsGameplayRollbackEnabled() const override { return m_armed && m_session.is_gameplay_rollback_enabled(); }
			bool IsGameplayRollbackEligible() const override { return m_armed && m_session.is_gameplay_rollback_eligible(); }
			bool IsMatchActiveForSlot(uint8_t slotBit) const override { return m_armed && m_session.is_match_active_for_slot(slotBit); }
			uint8_t GetGcSlotMask() const override { return m_armed ? m_session.gc_slot_mask() : 0u; }

			bool GetDeterministicCalendarTicks(uint64_t& ticksOut) const noexcept override
			{
				return m_armed && m_session.get_deterministic_calendar_ticks(ticksOut);
			}
			uint32_t ComputeGameplayChecksum(int32_t simFrame) override
			{
				return m_armed ? m_session.compute_gameplay_checksum(simFrame) : 0u;
			}
			std::string DescribeGameplayState() const override
			{
				return m_armed ? m_session.describe_gameplay_state() : std::string{};
			}
			std::string LookupGameplayChecksumTrace(int32_t simFrame) const override
			{
				return m_armed ? m_session.lookup_gameplay_checksum_trace(simFrame) : std::string{};
			}
			void ReseedMatchPrngNow() override
			{
				if (m_armed)
					m_session.reseed_match_prng_now();
			}
			void RequestReturnToCss() override
			{
				if (m_armed)
					m_session.request_return_to_css();
			}

			void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
			                            const Rollback::PadInput inputs[4],
			                            const GameCube::PadStatus gcInputs[4],
			                            uint32_t checksum) override
			{
				if (!m_armed)
					return;
				std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> slots{};
				uint8_t numPlayers = 0u;
				for (uint8_t s = 0u; s < 4u; ++s)
				{
					const bool active = ((activeSlotMask & (1u << s)) != 0u);
					if (!active)
						continue;
					numPlayers = static_cast<uint8_t>(s + 1u);
					slots[s].input_flags = smash4_online::kReplayInputFlagConnected;
					if ((gcSlotMask & (1u << s)) != 0u)
					{
						slots[s].pad = GcPadToSmash4Pad(gcInputs[s]);
					}
					else
					{
						const auto blob = Rollback::PackPadInputToWiiuNetBlob(
							inputs[s], Rollback::WiiuNetWireMode::Smash4CrossplayHpad, false);
						std::memcpy(&slots[s].pad, blob.data.data(), sizeof(slots[s].pad));
					}
				}
				const uint64_t syncHash = Rollback::GetCachedMatchRamHash();
				m_session.on_confirmed_frame(static_cast<int32_t>(frame), slots, syncHash, checksum, true,
					std::max<uint8_t>(2u, numPlayers));
			}

			uint32_t GetSyntheticPrincipalId() const override { return m_session.user_identity().synthetic_principal_id(); }
			std::string GetSyntheticAccountId() const override { return m_session.user_identity().synthetic_account_id(); }

			OnlinePlugin::LocalPadSource GetActiveLocalPadSource() const override
			{
				switch (m_host.active_local_pad_source())
				{
				case smash4_online::LocalPadSource::kGameCube: return OnlinePlugin::LocalPadSource::GameCube;
				case smash4_online::LocalPadSource::kKpad: return OnlinePlugin::LocalPadSource::Kpad;
				case smash4_online::LocalPadSource::kVpad:
				default: return OnlinePlugin::LocalPadSource::Vpad;
				}
			}
			uint32_t GetActiveLocalGcPort() const override { return m_host.active_local_gc_port(); }

			bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
			                     float& lx, float& ly, float& rx, float& ry) override
			{
				return m_armed && m_session.filter_vpad_input(channel, hold, trig, release, lx, ly, rx, ry);
			}
			bool FilterKpadInput(int channel, uint8_t devType, uint32_t& hold, uint32_t& trig, uint32_t& release,
			                     float& lx, float& ly, float& rx, float& ry) override
			{
				return m_armed && m_session.filter_kpad_input(channel, devType, hold, trig, release, lx, ly, rx, ry);
			}
			void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports) override
			{
				if (!m_armed)
					return;
				std::array<wiiunet::smash4::Smash4Pad, 4> s4{};
				for (size_t i = 0; i < 4u; ++i)
				{
					s4[i].buttons = static_cast<uint16_t>(ports[i].buttons & GameCube::BTN_MASK);
					s4[i].tl = ClampRetailTriggerByte(ports[i].triggerL);
					s4[i].tr = ClampRetailTriggerByte(ports[i].triggerR);
				}
				const auto origS4 = s4;
				m_session.filter_gc_adapter_ports(s4);
				for (size_t i = 0; i < 4u; ++i)
				{
					if (!ports[i].IsConnected())
						continue;
					ports[i].buttons = static_cast<uint16_t>((ports[i].buttons & ~GameCube::BTN_MASK) | (s4[i].buttons & GameCube::BTN_MASK));
					if (s4[i].tl != origS4[i].tl)
						ports[i].triggerL = static_cast<uint8_t>(std::min(255, static_cast<int>(s4[i].tl) + wiiunet::smash4::kTriggerDeadzone));
					if (s4[i].tr != origS4[i].tr)
						ports[i].triggerR = static_cast<uint8_t>(std::min(255, static_cast<int>(s4[i].tr) + wiiunet::smash4::kTriggerDeadzone));
				}
			}

			bool IsOverlayActive(bool padView) const override { return m_armed && m_session.is_overlay_active(padView); }
			bool WantsOverlayRender(bool padView) const override { return m_armed && m_session.wants_overlay_render(padView); }

			void PrepareOverlay(bool padView, float presentX, float presentY,
			                    float presentW, float presentH,
			                    float windowW, float windowH) override
			{
				if (!m_armed || padView)
					return;
				m_lastViewport.is_gamepad_view = padView;
				m_lastViewport.present_x = presentX;
				m_lastViewport.present_y = presentY;
				m_lastViewport.present_w = presentW;
				m_lastViewport.present_h = presentH;
				m_lastViewport.window_w = windowW;
				m_lastViewport.window_h = windowH;
				m_lastViewport.font_scale = 1.0f;
				m_session.prepare_overlay(m_lastViewport);
			}

			void RenderOverlay(float windowWidth, float windowHeight, float /*fontSize*/) override
			{
				if (!m_armed)
					return;
				auto vp = m_lastViewport;
				if (vp.present_w <= 0.0f || vp.present_h <= 0.0f)
				{
					vp.window_w = windowWidth;
					vp.window_h = windowHeight;
					vp.present_w = windowWidth;
					vp.present_h = windowHeight;
				}
				ImDrawList* bg = ImGui::GetBackgroundDrawList();
				ImDrawList* fg = ImGui::GetForegroundDrawList();
				m_session.render_overlay(vp, bg, fg);

				if (fg && m_session.ranked_sss().is_active())
				{
					const auto layout = smash4_online::stage_strike::compute_ranked_sss_card_layout(
						vp.present_x, vp.present_y, vp.present_w, vp.present_h);
					const float u = std::max(0.5f, vp.present_h / 1080.0f);
					const float pad = std::ceil(12.0f * u);
					if (void* lt = m_session.ranked_sss().left_card_texture())
					{
						fg->AddImage(reinterpret_cast<ImTextureID>(lt),
							ImVec2(layout.left_p1.card.x - pad, layout.left_p1.card.y - pad),
							ImVec2(layout.left_p1.card.x + layout.left_p1.card.w + pad,
							       layout.left_p1.card.y + layout.left_p1.card.h + pad));
					}
					if (void* rt = m_session.ranked_sss().right_card_texture())
					{
						fg->AddImage(reinterpret_cast<ImTextureID>(rt),
							ImVec2(layout.right_p2.card.x - pad, layout.right_p2.card.y - pad),
							ImVec2(layout.right_p2.card.x + layout.right_p2.card.w + pad,
							       layout.right_p2.card.y + layout.right_p2.card.h + pad));
					}
				}
			}

			void ReleaseOverlayGpuResources() override
			{
				if (m_armed)
					m_session.release_overlay_gpu_resources();
			}

			bool UseRetailHpadClamp() const override { return m_armed; }
			bool ShouldStripOnlineStartButton() const override { return m_armed && m_host.strip_online_start(); }
			bool SuppressVpadInGcMode() const override { return m_armed; }
			bool IsRumbleDisabled() const override { return m_rumbleDisabled; }

			OnlinePlugin::HarnessResult HandleHarnessCommand(const std::string& cmd, const picojson::object& args,
			                                                 picojson::object& res, std::string& errOut) override
			{
				if (cmd.rfind("forglory_", 0) != 0 && cmd != "status" && cmd != "return_to_css" &&
				    cmd != "replay_status" && cmd != "spectate_status")
					return OnlinePlugin::HarnessResult::Unhandled;
				const std::string trimmedCmd = (cmd.rfind("forglory_", 0) == 0) ? cmd.substr(9u) : cmd;
				const std::string argsJson = picojson::value(args).serialize();
				std::string outJson;
				if (!m_session.handle_harness_command(trimmedCmd, argsJson, outJson, errOut))
					return OnlinePlugin::HarnessResult::Error;
				picojson::value parsed;
				if (picojson::parse(parsed, outJson).empty() && parsed.is<picojson::object>())
					res = parsed.get<picojson::object>();
				return OnlinePlugin::HarnessResult::Ok;
			}

		private:
			WiiuNetTransportBridge m_transport;
			CemuPoyoSmash4Host m_host;
			smash4_online::OnlineSession m_session;
			smash4_online::OverlayViewport m_lastViewport{};
			bool m_armed = false;
			bool m_rumbleDisabled = true;
		};
	} // namespace

	bool IsEnabledByLaunchConfig() noexcept
	{
		return LaunchSettings::IsForGloryEnabled();
	}

	OnlinePlugin::IPlugin* GetPlugin()
	{
		static ForGloryOnlinePluginImpl s_instance;
		return &s_instance;
	}
} // namespace ForGloryOnline
