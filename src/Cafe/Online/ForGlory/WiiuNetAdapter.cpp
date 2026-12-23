#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "wiiunet/crc32.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace Rollback
{
	namespace
	{
		// Inverse of RetailClampStickCircle for already-clamped HPAD axis values:
		// round-trips through nn_hpad.cpp ClampStickCircle with 0 precision loss.
		uint8_t UnclampRetailStickAxis(int8_t clamped, int deadzone) noexcept
		{
			return wiiunet::smash4::unclamp_retail_stick_axis(clamped, deadzone);
		}

		uint8_t UnclampRetailTrigger(uint8_t clamped) noexcept
		{
			return wiiunet::smash4::unclamp_retail_trigger(clamped);
		}

		uint16_t MapVpadButtonsToSmash4Hpad(uint32_t vpadBits) noexcept
		{
			uint16_t h = 0u;
			if (vpadBits & 0x8000u) h |= wiiunet::smash4::kBtnA;
			if (vpadBits & 0x4000u) h |= wiiunet::smash4::kBtnB;
			if (vpadBits & 0x2000u) h |= wiiunet::smash4::kBtnX;
			if (vpadBits & 0x1000u) h |= wiiunet::smash4::kBtnY;
			if (vpadBits & 0x0800u) h |= wiiunet::smash4::kBtnLeft;
			if (vpadBits & 0x0400u) h |= wiiunet::smash4::kBtnRight;
			if (vpadBits & 0x0200u) h |= wiiunet::smash4::kBtnUp;
			if (vpadBits & 0x0100u) h |= wiiunet::smash4::kBtnDown;
			if (vpadBits & 0x0008u) h |= wiiunet::smash4::kBtnStart;
			if (vpadBits & 0x00C0u) h |= wiiunet::smash4::kBtnZ;
			if (vpadBits & 0x0010u) h |= wiiunet::smash4::kBtnR;
			if (vpadBits & 0x0020u) h |= wiiunet::smash4::kBtnL;
			return h;
		}

		uint32_t MapSmash4HpadToVpadButtons(uint16_t hpadBits) noexcept
		{
			uint32_t v = 0u;
			if (hpadBits & wiiunet::smash4::kBtnA)     v |= 0x8000u;
			if (hpadBits & wiiunet::smash4::kBtnB)     v |= 0x4000u;
			if (hpadBits & wiiunet::smash4::kBtnX)     v |= 0x2000u;
			if (hpadBits & wiiunet::smash4::kBtnY)     v |= 0x1000u;
			if (hpadBits & wiiunet::smash4::kBtnLeft)  v |= 0x0800u;
			if (hpadBits & wiiunet::smash4::kBtnRight) v |= 0x0400u;
			if (hpadBits & wiiunet::smash4::kBtnUp)    v |= 0x0200u;
			if (hpadBits & wiiunet::smash4::kBtnDown)  v |= 0x0100u;
			if (hpadBits & wiiunet::smash4::kBtnStart) v |= 0x0008u;
			if (hpadBits & wiiunet::smash4::kBtnZ)     v |= 0x0040u;
			if (hpadBits & wiiunet::smash4::kBtnR)     v |= 0x0010u;
			if (hpadBits & wiiunet::smash4::kBtnL)     v |= 0x0020u;
			return v;
		}
		inline float SanitizeFiniteFloat(float v, float lo, float hi) noexcept
		{
			return std::isfinite(v) ? std::clamp(v, lo, hi) : 0.0f;
		}

		std::atomic<bool> g_localGcTriggerFixEffective{ false };
		std::atomic<uint8_t> g_localGcTriggerFixThreshold{ wiiunet::smash4::kTriggerLine };
		std::atomic<uint8_t> g_localRectangleProfile{ 0xFFu }; // 0xFF = lazy-init from FORGLORY_RECTANGLE_MODE
		std::atomic<uint8_t> g_localRectanglePplusTauntShield{ 0xFFu }; // 0xFF = lazy-init from FORGLORY_RECTANGLE_PPLUS_TAUNT_SHIELD
	}

	void SetLocalGcTriggerFixPolicy(bool effectiveEnabled, uint8_t threshold) noexcept
	{
		g_localGcTriggerFixEffective.store(effectiveEnabled, std::memory_order_release);
		g_localGcTriggerFixThreshold.store(threshold, std::memory_order_release);
	}

	bool IsLocalGcTriggerFixEffective() noexcept
	{
		return g_localGcTriggerFixEffective.load(std::memory_order_acquire);
	}

	uint8_t GetLocalGcTriggerFixThreshold() noexcept
	{
		return g_localGcTriggerFixThreshold.load(std::memory_order_acquire);
	}

	void SetLocalRectangleProfile(wiiunet::smash4::RectangleProfile profile) noexcept
	{
		g_localRectangleProfile.store(static_cast<uint8_t>(profile), std::memory_order_release);
	}

	wiiunet::smash4::RectangleProfile GetLocalRectangleProfile() noexcept
	{
		uint8_t v = g_localRectangleProfile.load(std::memory_order_acquire);
		if (v == 0xFFu)
		{
			const auto parsed = wiiunet::smash4::rectangle_profile_from_env();
			const uint8_t pv = static_cast<uint8_t>(parsed);
			uint8_t expected = 0xFFu;
			(void)g_localRectangleProfile.compare_exchange_strong(expected, pv, std::memory_order_acq_rel);
			v = g_localRectangleProfile.load(std::memory_order_acquire);
		}
		if (v > static_cast<uint8_t>(wiiunet::smash4::RectangleProfile::Ultimate))
			return wiiunet::smash4::RectangleProfile::Off;
		return static_cast<wiiunet::smash4::RectangleProfile>(v);
	}

	void SetLocalRectanglePplusTauntShield(bool enabled) noexcept
	{
		g_localRectanglePplusTauntShield.store(enabled ? 1u : 0u, std::memory_order_release);
	}

	bool GetLocalRectanglePplusTauntShield() noexcept
	{
		uint8_t v = g_localRectanglePplusTauntShield.load(std::memory_order_acquire);
		if (v == 0xFFu)
		{
			const uint8_t parsed = wiiunet::smash4::rectangle_pplus_taunt_shield_from_env() ? 1u : 0u;
			uint8_t expected = 0xFFu;
			(void)g_localRectanglePplusTauntShield.compare_exchange_strong(expected, parsed, std::memory_order_acq_rel);
			v = g_localRectanglePplusTauntShield.load(std::memory_order_acquire);
		}
		return v != 0u;
	}

	bool UseWiiuNetBackend() noexcept
	{
		const char* env = std::getenv("CEMU_ROLLBACK_BACKEND");
		if (env && env[0])
		{
			if (std::strcmp(env, "legacy") == 0 || std::strcmp(env, "gekkonet") == 0 || env[0] == '0')
				return false;
			return std::strcmp(env, "wiiunet") == 0 || env[0] == '1';
		}
		const char* fgOnline = std::getenv("FORGLORY_ONLINE");
		if (fgOnline && fgOnline[0] != '\0' && fgOnline[0] != '0')
			return true;
		const char* fgMode = std::getenv("FORGLORY_MODE");
		if (fgMode && fgMode[0] != '\0' && fgMode[0] != '0')
			return true;
		const char* xp = std::getenv("CEMU_CROSSPLAY_MODE");
		return xp && xp[0] != '\0' && xp[0] != '0' && std::strcmp(xp, "off") != 0 && std::strcmp(xp, "false") != 0;
	}

	wiiunet::InputBlob PackPadInputToWiiuNetBlob(const PadInput& in, WiiuNetWireMode mode, bool gcMode) noexcept
	{
		if (mode == WiiuNetWireMode::Smash4CrossplayHpad)
		{
			wiiunet::smash4::Smash4Pad pad{};
			if (in.hasRawGC)
			{
				// Avoid double-applying RectangleProfile if SampleLocalHostPad already normalized
				// raw hardware bytes into retail-equivalent space (preProcessed == true).
				const auto effectiveProfile = in.rawGC.preProcessed
					? wiiunet::smash4::RectangleProfile::Off
					: GetLocalRectangleProfile();
				const bool effectiveTauntShield =
					(!in.rawGC.preProcessed &&
					 effectiveProfile == wiiunet::smash4::RectangleProfile::ProjectPlus &&
					 GetLocalRectanglePplusTauntShield());
				pad = wiiunet::smash4::map_raw_gc_to_smash4_pad(
					in.rawGC.buttons,
					in.rawGC.stickX, in.rawGC.stickY,
					in.rawGC.cStickX, in.rawGC.cStickY,
					in.rawGC.triggerL, in.rawGC.triggerR,
					effectiveProfile,
					effectiveTauntShield);
				// Pre-wire desync-immune per-player GC Trigger Fix (hard-locked OFF on Vanilla;
				// applied strictly to local outgoing input BEFORE wire packing; idempotent).
				wiiunet::smash4::apply_local_gc_trigger_fix(
					pad,
					IsLocalGcTriggerFixEffective(),
					GetLocalGcTriggerFixThreshold());
			}
			else
			{
				pad.buttons = MapVpadButtonsToSmash4Hpad(in.buttons);
				pad.sx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(std::lrint(SanitizeFiniteFloat(in.lx, -1.0f, 1.0f) * wiiunet::smash4::kStickMax)),
				                                             -wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
				pad.sy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(std::lrint(SanitizeFiniteFloat(in.ly, -1.0f, 1.0f) * wiiunet::smash4::kStickMax)),
				                                             -wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
				wiiunet::smash4::clamp_stick_circle_radius(pad.sx, pad.sy, wiiunet::smash4::kStickMax);
				pad.cx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(std::lrint(SanitizeFiniteFloat(in.rx, -1.0f, 1.0f) * wiiunet::smash4::kSubstickMax)),
				                                             -wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
				pad.cy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(std::lrint(SanitizeFiniteFloat(in.ry, -1.0f, 1.0f) * wiiunet::smash4::kSubstickMax)),
				                                             -wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
				wiiunet::smash4::clamp_stick_circle_radius(pad.cx, pad.cy, wiiunet::smash4::kSubstickMax);
				pad.tl = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lrint(SanitizeFiniteFloat(in.triggerL, 0.0f, 1.0f) * wiiunet::smash4::kTriggerMax)),
				                                              0, wiiunet::smash4::kTriggerMax));
				pad.tr = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lrint(SanitizeFiniteFloat(in.triggerR, 0.0f, 1.0f) * wiiunet::smash4::kTriggerMax)),
				                                              0, wiiunet::smash4::kTriggerMax));
				wiiunet::smash4::apply_local_gc_trigger_fix(
					pad,
					IsLocalGcTriggerFixEffective(),
					GetLocalGcTriggerFixThreshold());
			}
			return wiiunet::smash4::pack_smash4_blob(pad, wiiunet::kInputFlagConnected);
		}

		// Whole-catalogue 14-byte GenericVpadWireInput
		wiiunet::smash4::GenericVpadWireInput wire{};
		if (gcMode && in.hasRawGC)
		{
			wire.buttons = static_cast<uint32_t>(in.rawGC.buttons & 0x0FFFu);
			wire.lx = static_cast<int16_t>(in.rawGC.stickX);
			wire.ly = static_cast<int16_t>(in.rawGC.stickY);
			wire.rx = static_cast<int16_t>(in.rawGC.cStickX);
			wire.ry = static_cast<int16_t>(in.rawGC.cStickY);
			wire.tl = in.rawGC.triggerL;
			wire.tr = in.rawGC.triggerR;
		}
		else
		{
			auto qAxis = [](float v) noexcept -> int16_t {
				return static_cast<int16_t>(std::lrint(SanitizeFiniteFloat(v, -1.0f, 1.0f) * 32767.0f));
			};
			wire.buttons = in.buttons;
			wire.lx = qAxis(in.lx);
			wire.ly = qAxis(in.ly);
			wire.rx = qAxis(in.rx);
			wire.ry = qAxis(in.ry);
			wire.tl = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lrint(SanitizeFiniteFloat(in.triggerL, 0.0f, 1.0f) * 255.0f)), 0, 255));
			wire.tr = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lrint(SanitizeFiniteFloat(in.triggerR, 0.0f, 1.0f) * 255.0f)), 0, 255));
		}
		return wiiunet::smash4::pack_vpad_blob(wire, wiiunet::kInputFlagConnected);
	}

	void UnpackWiiuNetBlobToPadInput(const wiiunet::InputBlob& blob,
	                                 WiiuNetWireMode mode,
	                                 bool gcMode,
	                                 PadInput& outPad,
	                                 GameCube::PadStatus& outGc) noexcept
	{
		outPad = PadInput{};
		outGc = GameCube::PadStatus::Neutral();

		if (mode == WiiuNetWireMode::Smash4CrossplayHpad)
		{
			const wiiunet::smash4::Smash4Pad pad = wiiunet::smash4::unpack_smash4_blob(blob);
			outGc.type = GameCube::ControllerType::Wired;
			outGc.buttons = static_cast<uint16_t>(pad.buttons & 0x0FFFu);
			outGc.stickX = UnclampRetailStickAxis(pad.sx, wiiunet::smash4::kStickDeadzone);
			outGc.stickY = UnclampRetailStickAxis(pad.sy, wiiunet::smash4::kStickDeadzone);
			outGc.cStickX = UnclampRetailStickAxis(pad.cx, wiiunet::smash4::kSubstickDeadzone);
			outGc.cStickY = UnclampRetailStickAxis(pad.cy, wiiunet::smash4::kSubstickDeadzone);
			outGc.triggerL = UnclampRetailTrigger(pad.tl);
			outGc.triggerR = UnclampRetailTrigger(pad.tr);

			outPad.hasRawGC = true;
			outPad.rawGC = outGc;
			outPad.buttons = MapSmash4HpadToVpadButtons(outGc.buttons);
			outPad.lx = static_cast<float>(pad.sx) / static_cast<float>(wiiunet::smash4::kStickMax);
			outPad.ly = static_cast<float>(pad.sy) / static_cast<float>(wiiunet::smash4::kStickMax);
			outPad.rx = static_cast<float>(pad.cx) / static_cast<float>(wiiunet::smash4::kSubstickMax);
			outPad.ry = static_cast<float>(pad.cy) / static_cast<float>(wiiunet::smash4::kSubstickMax);
			outPad.triggerL = static_cast<float>(pad.tl) / static_cast<float>(wiiunet::smash4::kTriggerMax);
			outPad.triggerR = static_cast<float>(pad.tr) / static_cast<float>(wiiunet::smash4::kTriggerMax);
			return;
		}

		const wiiunet::smash4::GenericVpadWireInput wire = wiiunet::smash4::unpack_vpad_blob(blob);
		if (gcMode)
		{
			outGc.type = GameCube::ControllerType::Wired;
			outGc.buttons = static_cast<uint16_t>(wire.buttons & 0x0FFFu);
			outGc.stickX = static_cast<uint8_t>(std::clamp<int>(wire.lx, 0, 255));
			outGc.stickY = static_cast<uint8_t>(std::clamp<int>(wire.ly, 0, 255));
			outGc.cStickX = static_cast<uint8_t>(std::clamp<int>(wire.rx, 0, 255));
			outGc.cStickY = static_cast<uint8_t>(std::clamp<int>(wire.ry, 0, 255));
			outGc.triggerL = wire.tl;
			outGc.triggerR = wire.tr;

			outPad.hasRawGC = true;
			outPad.rawGC = outGc;
			outPad.buttons = wire.buttons;
			outPad.lx = std::clamp((static_cast<float>(outGc.stickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			outPad.ly = std::clamp((static_cast<float>(outGc.stickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			outPad.rx = std::clamp((static_cast<float>(outGc.cStickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			outPad.ry = std::clamp((static_cast<float>(outGc.cStickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			outPad.triggerL = static_cast<float>(outGc.triggerL) / 255.0f;
			outPad.triggerR = static_cast<float>(outGc.triggerR) / 255.0f;
			return;
		}

		outPad.buttons = wire.buttons;
		outPad.lx = static_cast<float>(wire.lx) / 32767.0f;
		outPad.ly = static_cast<float>(wire.ly) / 32767.0f;
		outPad.rx = static_cast<float>(wire.rx) / 32767.0f;
		outPad.ry = static_cast<float>(wire.ry) / 32767.0f;
		outPad.triggerL = static_cast<float>(wire.tl) / 255.0f;
		outPad.triggerR = static_cast<float>(wire.tr) / 255.0f;
	}

	WiiuNetAdapter::WiiuNetAdapter() = default;

	WiiuNetAdapter::~WiiuNetAdapter()
	{
		Shutdown();
	}

	uint64_t WiiuNetAdapter::NowUs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now().time_since_epoch())
				.count());
	}

	uint8_t WiiuNetAdapter::InputSizeBytes() const noexcept
	{
		return (m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad)
			? wiiunet::smash4::kSmash4InputSize
			: wiiunet::smash4::kGenericVpadInputSize;
	}

	const wiiunet::InputClassifierVTable* WiiuNetAdapter::ActiveClassifier() const noexcept
	{
		return (m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad)
			? &wiiunet::smash4::smash4_hpad_classifier()
			: &wiiunet::smash4::generic_vpad_classifier();
	}

	bool WiiuNetAdapter::OpenSocket(const WiiuNetConfig& cfg, std::string& outErr)
	{
		Shutdown();
		m_cfg = cfg;
		m_stopRequested.store(false, std::memory_order_release);
		m_disconnected.store(false, std::memory_order_release);
		m_lastError.clear();

		if (!m_cfg.relayHost.empty() && m_cfg.relayPort != 0u)
		{
			wiiunet::RelayConfig rcfg{};
			rcfg.bind_host = m_cfg.bindHost;
			rcfg.external_port = m_cfg.listenPort;
			rcfg.relay_host = m_cfg.relayHost;
			rcfg.relay_port = m_cfg.relayPort;
			rcfg.match_id = m_cfg.relayRoomId ? m_cfg.relayRoomId : m_cfg.sessionId;
			rcfg.relay_token = m_cfg.relayToken;
			rcfg.relay_expiry_s = m_cfg.relayExpiryS;
			rcfg.connect_token = (m_cfg.connectToken != 0u) ? m_cfg.connectToken : m_cfg.relayToken;
			rcfg.local_slot = m_cfg.localSlot;
			rcfg.num_players = std::clamp(m_cfg.numPlayers, 2, wiiunet::kMaxPlayers);

			bool hasAnyDirectPeer = false;
			for (int s = 0; s < rcfg.num_players; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				wiiunet::RelayPeerTarget tgt{};
				tgt.slot = s;
				for (const auto& ep : m_cfg.peers)
				{
					if (ep.slot == s && !ep.host.empty() && ep.port != 0u)
					{
						tgt.external_host = ep.host;
						tgt.external_port = ep.port;
						hasAnyDirectPeer = true;
						break;
					}
				}
				rcfg.peers.push_back(std::move(tgt));
			}
			rcfg.policy = hasAnyDirectPeer ? wiiunet::RelayPolicy::kAuto : wiiunet::RelayPolicy::kRelayOnly;

			if (!m_relay.open(rcfg, outErr) || !m_relay.start(outErr))
			{
				m_relay.close();
				m_lastError = outErr;
				return false;
			}
			m_relayActive = true;

			const auto bridgePeers = m_relay.bridge_endpoints();
			if (!m_transport.open("127.0.0.1", 0u, bridgePeers, m_cfg.impairment, outErr))
			{
				m_relay.close();
				m_relayActive = false;
				m_lastError = outErr;
				return false;
			}
			m_relay.set_local_transport_port(m_transport.bound_port());
			return true;
		}

		if (!m_transport.open(m_cfg.bindHost, m_cfg.listenPort, m_cfg.peers, m_cfg.impairment, outErr))
		{
			m_lastError = outErr;
			return false;
		}
		return true;
	}

	bool WiiuNetAdapter::SetPeer(const wiiunet::PeerEndpoint& ep, std::string& outErr)
	{
		if (!m_transport.set_peer(ep, outErr))
		{
			m_lastError = outErr;
			return false;
		}
		bool updated = false;
		for (auto& p : m_cfg.peers)
		{
			if (p.slot == ep.slot)
			{
				p = ep;
				updated = true;
				break;
			}
		}
		if (!updated)
			m_cfg.peers.push_back(ep);
		return true;
	}

	bool WiiuNetAdapter::CompleteHandshake(std::string& outErr)
	{
		wiiunet::HandshakeConfig hcfg{};
		hcfg.session_id = m_cfg.sessionId;
		hcfg.local_slot = m_cfg.localSlot;
		hcfg.num_players = m_cfg.numPlayers;
		hcfg.local_delay = m_cfg.localDelay;
		hcfg.max_rollback = std::clamp(m_cfg.maxRollback, 1, wiiunet::kMaxRollbackFrames);
		hcfg.content_manifest_hash = m_cfg.contentManifestHash;
		hcfg.timeout_ms = m_cfg.handshakeTimeoutMs;
		uint8_t localCaps = 0u;
		if (m_cfg.enableCompression) localCaps |= wiiunet::kWireFlagCapXorRle;
		if (m_cfg.enableBundling) localCaps |= wiiunet::kWireFlagCapBundle;
		if (m_cfg.enableEarlyPiggyback) localCaps |= wiiunet::kWireFlagCapEarlyPiggyback;
		hcfg.local_caps = localCaps;
		hcfg.local_session_seed = m_cfg.localSessionSeed;
		hcfg.explicit_session_seed = m_cfg.explicitSessionSeed;
		hcfg.local_sim_version = m_cfg.localSimVersion;
		hcfg.local_render_skip_mode = m_cfg.localRenderSkipMode;
		hcfg.local_checksum_mode = (m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad)
			? wiiunet::kChecksumModeCrossplayV2
			: wiiunet::kChecksumModeFullRam;
		hcfg.local_app_blob = m_cfg.localAppBlob;

		m_handshake = m_transport.perform_handshake(hcfg);
		if (!m_handshake.ok)
		{
			outErr = m_handshake.error.empty() ? "libwiiunet handshake failed" : m_handshake.error;
			m_lastError = outErr;
			return false;
		}

		wiiunet::SessionConfig scfg{};
		scfg.session_id = m_cfg.sessionId;
		scfg.num_players = m_cfg.numPlayers;
		scfg.local_slot = m_cfg.localSlot;
		scfg.local_delay = m_cfg.localDelay;
		scfg.max_rollback = std::clamp(m_cfg.maxRollback, 1, wiiunet::kMaxRollbackFrames);
		scfg.desync_check_interval = 30;
		scfg.input_size = InputSizeBytes();
		scfg.classifier = ActiveClassifier();
		scfg.enable_early_inputs = m_cfg.enableEarlyInputs;
		scfg.nominal_frame_period_us = m_cfg.nominalFramePeriodUs;
		scfg.enable_time_sync = true;
		scfg.enable_peer_follow = true;
		scfg.enable_input_compression = (m_handshake.negotiated_caps & wiiunet::kWireFlagCapXorRle) != 0u;
		scfg.enable_packet_bundling = (m_handshake.negotiated_caps & wiiunet::kWireFlagCapBundle) != 0u;
		scfg.enable_early_piggyback = (m_handshake.negotiated_caps & wiiunet::kWireFlagCapEarlyPiggyback) != 0u;
		scfg.skip_final_resim_draw = true;
		scfg.disconnect_timeout_us = m_cfg.disconnectTimeoutUs;

		m_session.reset(scfg);
		for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
		{
			if (s != m_cfg.localSlot)
				m_session.set_peer_capabilities(s, m_handshake.peer_caps[static_cast<size_t>(s)]);
		}

		m_earlyThrottle.configure(InputSizeBytes(), ActiveClassifier());
		m_earlyThrottle.reset_frame(0, m_lastSentLocal.data.data());
		m_earlyDamper.reset();
		m_earlySeq = 0u;
		m_hasLastEarly = false;
		m_framesSimulated = 0u;
		m_frame0BarrierPending = false;
		m_stallStartUs.store(0u, std::memory_order_release);
		m_stallWaits = 0u;
		m_suggestionsSent = 0u;
		m_nextFrameWallUs = NowUs();
		m_connected.store(true, std::memory_order_release);
		m_disconnected.store(false, std::memory_order_release);
		return true;
	}

	bool WiiuNetAdapter::Start(const WiiuNetConfig& cfg, std::string& outErr)
	{
		if (!OpenSocket(cfg, outErr))
			return false;
		if (!CompleteHandshake(outErr))
		{
			m_transport.close();
			return false;
		}
		return true;
	}

	void WiiuNetAdapter::Shutdown()
	{
		ClearCachedBarrierAck();
		m_stallStartUs.store(0u, std::memory_order_release);
		m_stopRequested.store(true, std::memory_order_release);
		if (m_connected.exchange(false, std::memory_order_acq_rel) && m_transport.is_open())
		{
			// Best-effort clean disconnect notification so remote peers do not stall on timeout.
			wiiunet::WirePacket disc{};
			disc.type = wiiunet::PacketType::kDisconnect;
			disc.session_id = m_cfg.sessionId;
			disc.sender_slot = static_cast<uint8_t>(m_cfg.localSlot);
			disc.seq = 0u;
			disc.ack_frame = m_session.confirmed_frame();
			std::array<uint8_t, wiiunet::kMaxDatagramBytes> buf{};
			size_t len = 0u;
			if (wiiunet::encode_wire_packet(disc, buf, len, InputSizeBytes()))
			{
				const uint64_t nowUs = NowUs();
				for (const auto& ep : m_cfg.peers)
				{
					if (ep.slot >= 0 && ep.slot != m_cfg.localSlot)
						m_transport.send_to_slot(ep.slot, buf.data(), len, nowUs, /*bypass_impairment=*/true);
				}
			}
		}
		m_transport.close();
		if (m_relayActive)
		{
			m_relay.close();
			m_relayActive = false;
		}
	}

	void WiiuNetAdapter::FlushOutbox(uint64_t nowUs) noexcept
	{
		struct FlushCtx
		{
			wiiunet::RollbackTransport* transport;
			uint64_t nowUs;
		} ctx{&m_transport, nowUs};
		m_session.drain_outgoing_cb(&ctx, [](void* raw, int targetSlot, const uint8_t* data, size_t len) {
			auto* c = static_cast<FlushCtx*>(raw);
			c->transport->send_to_slot(targetSlot, data, len, c->nowUs);
		});
		m_transport.flush_outgoing(nowUs);
	}

	void WiiuNetAdapter::UpdateDisconnectedFlag() noexcept
	{
		if (m_session.any_peer_disconnected())
			m_disconnected.store(true, std::memory_order_release);
	}

	size_t WiiuNetAdapter::PollNetwork(uint64_t nowUs) noexcept
	{
		if (!m_transport.is_open())
			return 0u;

		struct RecvCtx
		{
			WiiuNetAdapter* self;
			uint64_t nowUs;
		} rctx{this, nowUs};

		const size_t rxCount = m_transport.drain_recv_cb(&rctx, [](void* raw, const uint8_t* data, size_t len, int fromSlot) {
			auto* c = static_cast<RecvCtx*>(raw);
			auto* self = c->self;
			const uint8_t localCaps = static_cast<uint8_t>(
				(self->m_cfg.enableCompression ? wiiunet::kWireFlagCapXorRle : 0u) |
				(self->m_cfg.enableBundling ? wiiunet::kWireFlagCapBundle : 0u) |
				(self->m_cfg.enableEarlyPiggyback ? wiiunet::kWireFlagCapEarlyPiggyback : 0u));
			self->m_transport.maybe_reply_late_handshake(
				data, len,
				self->m_cfg.sessionId, self->m_cfg.localSlot, self->m_cfg.numPlayers,
				self->m_cfg.localDelay, std::clamp(self->m_cfg.maxRollback, 1, wiiunet::kMaxRollbackFrames),
				self->m_cfg.contentManifestHash, c->nowUs, localCaps,
				self->m_handshake.negotiated_session_seed, fromSlot);

			// Reply to late retransmitted kSetupBarrier during MeleeScene load so peers exit barrier cleanly.
			if (self->m_hasCachedBarrierAck && self->m_cachedBarrierAckLen > 0u &&
			    len >= wiiunet::kWireHeaderBytes + wiiunet::kWireCrcBytes &&
			    data[5] == static_cast<uint8_t>(wiiunet::PacketType::kSetupBarrier))
			{
				wiiunet::WirePacket bp{};
				if (wiiunet::decode_wire_packet(std::span<const uint8_t>(data, len), bp, self->InputSizeBytes(), self->ActiveClassifier()) &&
				    bp.type == wiiunet::PacketType::kSetupBarrier &&
				    bp.session_id == self->m_cfg.sessionId &&
				    bp.setup_seq == self->m_cachedBarrierSetupSeq &&
				    bp.setup_match_index == self->m_cachedBarrierMatchIndex &&
				    bp.barrier_setup_key == self->m_cachedBarrierSetupKey &&
				    fromSlot >= 0 && fromSlot != self->m_cfg.localSlot)
				{
					self->m_transport.send_to_slot(fromSlot, self->m_cachedBarrierAckBuf.data(),
						self->m_cachedBarrierAckLen, c->nowUs, true);
					return;
				}
			}

			// Ignore setup control packets that are not rollback gameplay inputs/acks.
			if (len >= wiiunet::kWireHeaderBytes + wiiunet::kWireCrcBytes &&
			    (data[5] == static_cast<uint8_t>(wiiunet::PacketType::kMatchSetupChunk) ||
			     data[5] == static_cast<uint8_t>(wiiunet::PacketType::kSetupBarrier) ||
			     data[5] == static_cast<uint8_t>(wiiunet::PacketType::kSetupBarrierAck) ||
			     data[5] == static_cast<uint8_t>(wiiunet::PacketType::kSetupHeartbeat)))
			{
				return;
			}

			// Intercept PacketType::kGameSetupAction (12) for LRAS / Salty Runback / MatchResult / S4RR / S4RN / S4RQ.
			if (len >= wiiunet::kWireHeaderBytes + wiiunet::kWireCrcBytes &&
			    data[5] == static_cast<uint8_t>(wiiunet::PacketType::kGameSetupAction))
			{
				wiiunet::WirePacket wp{};
				if (wiiunet::decode_wire_packet(std::span<const uint8_t>(data, len), wp, self->InputSizeBytes(), self->ActiveClassifier()) &&
				    wp.type == wiiunet::PacketType::kGameSetupAction)
				{
					// Authenticate session_id + sender_slot against active peer slot (P1-6).
					const bool sessionOk = (wp.session_id == self->m_cfg.sessionId);
					const bool slotOk = (fromSlot >= 0 && fromSlot < self->m_cfg.numPlayers &&
					                     fromSlot != self->m_cfg.localSlot &&
					                     wp.sender_slot == static_cast<uint8_t>(fromSlot));
					if (sessionOk && slotOk && self->m_rxSetupActions.size() < 64u)
					{
						ReceivedSetupAction act{};
						act.fromSlot = static_cast<uint8_t>(fromSlot);
						act.actionKind = wp.setup_action_kind;
						act.targetSlot = wp.setup_target_slot;
						act.setupSeq = wp.setup_seq;
						act.matchIndex = wp.setup_match_index;
						act.payloadLen = wp.setup_payload_len;
						act.payload = wp.setup_payload;
						self->m_rxSetupActions.push_back(act);
					}
					return;
				}
			}
			self->m_session.on_packet_received(std::span<const uint8_t>(data, len), c->nowUs, fromSlot);
		});

		m_session.tick_network(nowUs);
		FlushOutbox(nowUs);
		UpdateDisconnectedFlag();
		return rxCount;
	}

	bool WiiuNetAdapter::MaybeSendEarlyInput(int32_t targetFrame, const PadInput& sampled, uint64_t nowUs) noexcept
	{
		if (!m_cfg.enableEarlyInputs || !m_connected.load(std::memory_order_acquire))
			return false;
		if (!m_earlyDamper.allow_send())
		{
			m_earlyDamper.note_suppressed();
			return false;
		}
		if (targetFrame != m_earlyThrottle.target_frame())
			m_earlyThrottle.reset_frame(targetFrame, m_lastSentLocal.data.data());

		const wiiunet::InputBlob cur = PackPadInputToWiiuNetBlob(sampled, m_cfg.mode, m_cfg.gcMode);
		const uint8_t inSize = InputSizeBytes();
		bool isFollowUp = false;
		if (!m_earlyThrottle.should_send(static_cast<int64_t>(nowUs) * 1000ll,
		                                 cur.data.data(),
		                                 wiiunet::EarlyRules::kAllEdges,
		                                 isFollowUp))
		{
			return false;
		}

		const uint16_t seq = ++m_earlySeq;
		if (m_session.submit_local_early_input(targetFrame, seq, std::span<const uint8_t>(cur.data.data(), inSize), cur.flags))
		{
			m_lastEarlyPayload = cur;
			m_hasLastEarly = true;
			m_suggestionsSent++;
			FlushOutbox(nowUs);
			return true;
		}
		return false;
	}

	void WiiuNetAdapter::PaceAndSampleSubframe(int32_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal)
	{
		const uint64_t baseUs = static_cast<uint64_t>(m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16667u);
		const int32_t deltaUs = m_session.recommended_pace_delta_us();
		const int64_t adjUs = std::clamp<int64_t>(static_cast<int64_t>(deltaUs), -1500ll, 1500ll);
		const uint64_t periodUs = static_cast<uint64_t>(static_cast<int64_t>(baseUs) + adjUs);

		const uint64_t frameStartUs = m_nextFrameWallUs;
		m_nextFrameWallUs += periodUs;
		const uint64_t now0 = NowUs();
		if (now0 > m_nextFrameWallUs + baseUs)
			m_nextFrameWallUs = now0;

		while (!m_stopRequested.load(std::memory_order_acquire))
		{
			const uint64_t now = NowUs();
			if (!m_disconnected.load(std::memory_order_acquire))
			{
				PollNetwork(now);
				if (m_cfg.enableEarlyInputs && sampleLocal && periodUs > 0u)
				{
					const double phase = std::clamp(
						(now > frameStartUs) ? static_cast<double>(now - frameStartUs) / static_cast<double>(periodUs) : 0.0,
						0.0, 0.99);
					if (phase >= 0.05)
						MaybeSendEarlyInput(nextInputFrame, sampleLocal(phase), now);
				}
			}
			if (now >= m_nextFrameWallUs)
				break;
			const uint64_t remUs = m_nextFrameWallUs - now;
			std::this_thread::sleep_for(std::chrono::microseconds(std::min<uint64_t>(remUs, 1000ull)));
		}
	}

	bool WiiuNetAdapter::StepSession(const PadInput& localInput,
	                                 uint64_t nowUs,
	                                 const std::function<bool(int32_t frame)>& onLoad,
	                                 std::vector<WiiuNetAdvanceOp>& outOps,
	                                 bool blockingWait)
	{
		outOps.clear();
		if (!m_connected.load(std::memory_order_acquire) ||
		    m_stopRequested.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire))
			return false;

		const wiiunet::InputBlob localBlob = PackPadInputToWiiuNetBlob(localInput, m_cfg.mode, m_cfg.gcMode);
		m_session.submit_local_input(localBlob, nowUs);
		m_lastSentLocal = localBlob;
		m_hasLastEarly = false;
		FlushOutbox(nowUs);

		// Frame-0 Ready Barrier (matching 4glory-jit live_rollback.cpp:2690-2766):
		// wait until all remote peers confirm frame 0 before starting the 60 Hz pacing clock
		// so asymmetric g_cow.Init / save0 load latency never triggers a Frame 0..8 rollback storm.
		if (m_frame0BarrierPending && m_framesSimulated == 0u && blockingWait)
		{
			m_frame0BarrierPending = false;
			const uint64_t barrierStartUs = NowUs();
			m_stallStartUs.store(barrierStartUs, std::memory_order_release);
			const uint64_t barrierTimeoutUs = (m_cfg.disconnectTimeoutUs > 0u)
				? m_cfg.disconnectTimeoutUs
				: 7'000'000ull;
			bool barrierTimedOut = false;
			while (!m_stopRequested.load(std::memory_order_acquire) &&
			       !m_session.all_remote_peers_confirmed_frame(0))
			{
				const uint64_t curUs = NowUs();
				if (curUs > barrierStartUs && (curUs - barrierStartUs) >= barrierTimeoutUs)
				{
					barrierTimedOut = true;
					break;
				}
				PollNetwork(curUs);
				if (m_session.all_remote_peers_confirmed_frame(0) || m_session.any_peer_disconnected())
					break;
				m_transport.wait_readable(1);
			}
			m_stallStartUs.store(0u, std::memory_order_release);
			if (m_session.any_peer_disconnected() || barrierTimedOut)
			{
				m_disconnected.store(true, std::memory_order_release);
				m_lastError = barrierTimedOut ? "frame 0 barrier timeout" : "remote peer disconnected at frame 0";
				return false;
			}
			m_nextFrameWallUs = NowUs();
		}

		const uint64_t stallStartUs = nowUs;
		bool stallingRecorded = false;
		wiiunet::StepPlan plan{};
		while (!m_stopRequested.load(std::memory_order_acquire))
		{
			const uint64_t curUs = blockingWait ? NowUs() : nowUs;
			PollNetwork(curUs);
			plan = m_session.plan_step(curUs, /*allow_advance=*/true);
			FlushOutbox(curUs);

			if (!plan.stalled && plan.step_count > 0)
			{
				if (stallingRecorded)
					m_stallStartUs.store(0u, std::memory_order_release);
				break;
			}

			if (m_session.any_peer_disconnected())
			{
				m_stallStartUs.store(0u, std::memory_order_release);
				m_disconnected.store(true, std::memory_order_release);
				m_lastError = "remote peer disconnected";
				return false;
			}
			if (!blockingWait)
				return false;

			if (!stallingRecorded)
			{
				stallingRecorded = true;
				m_stallStartUs.store(stallStartUs, std::memory_order_release);
			}
			m_stallWaits++;
			if (m_cfg.disconnectTimeoutUs > 0u && curUs > stallStartUs && (curUs - stallStartUs) >= m_cfg.disconnectTimeoutUs)
			{
				m_stallStartUs.store(0u, std::memory_order_release);
				m_disconnected.store(true, std::memory_order_release);
				m_lastError = "rollback stall watchdog timeout";
				return false;
			}
			m_transport.wait_readable(1);
		}
		if (stallingRecorded)
			m_stallStartUs.store(0u, std::memory_order_release);

		if (m_stopRequested.load(std::memory_order_acquire) || plan.step_count <= 0)
			return false;

		if (plan.need_rollback && onLoad)
		{
			if (!onLoad(plan.rollback_target_frame))
			{
				m_lastError = "failed to restore rollback snapshot";
				m_disconnected.store(true, std::memory_order_release);
				return false;
			}
		}

		const uint8_t activeMask = static_cast<uint8_t>((1u << std::min(m_cfg.numPlayers, wiiunet::kMaxPlayers)) - 1u);
		for (int32_t i = 0; i < plan.step_count; ++i)
		{
			const auto& step = plan.steps[static_cast<size_t>(i)];
			WiiuNetAdvanceOp op{};
			op.frame = step.frame;
			op.rollingBack = plan.need_rollback && (i < plan.resim_count);
			op.saveAfter = true;
			op.saveFrame = step.frame + 1;
			op.numPlayers = static_cast<uint8_t>(m_cfg.numPlayers);
			op.activeSlotMask = activeMask;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				op.rawBlobs[static_cast<size_t>(s)] = step.slots[static_cast<size_t>(s)];
				UnpackWiiuNetBlobToPadInput(step.slots[static_cast<size_t>(s)],
				                            m_cfg.mode, m_cfg.gcMode,
				                            op.inputs[static_cast<size_t>(s)],
				                            op.gcInputs[static_cast<size_t>(s)]);
			}
			outOps.push_back(op);
		}

		m_framesSimulated++;
		return !outOps.empty();
	}

	bool WiiuNetAdapter::FlushPendingRollback(uint64_t nowUs,
	                                          const std::function<bool(int32_t frame)>& onLoad,
	                                          std::vector<WiiuNetAdvanceOp>& outOps)
	{
		outOps.clear();
		if (!m_connected.load(std::memory_order_acquire))
			return false;
		PollNetwork(nowUs);
		const wiiunet::StepPlan plan = m_session.plan_step(nowUs, /*allow_advance=*/false);
		FlushOutbox(nowUs);
		if (!plan.need_rollback || plan.step_count <= 0)
			return false;
		if (onLoad && !onLoad(plan.rollback_target_frame))
			return false;
		const uint8_t activeMask = static_cast<uint8_t>((1u << std::min(m_cfg.numPlayers, wiiunet::kMaxPlayers)) - 1u);
		for (int32_t i = 0; i < plan.step_count; ++i)
		{
			const auto& step = plan.steps[static_cast<size_t>(i)];
			WiiuNetAdvanceOp op{};
			op.frame = step.frame;
			op.rollingBack = true;
			op.saveAfter = true;
			op.saveFrame = step.frame + 1;
			op.numPlayers = static_cast<uint8_t>(m_cfg.numPlayers);
			op.activeSlotMask = activeMask;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				op.rawBlobs[static_cast<size_t>(s)] = step.slots[static_cast<size_t>(s)];
				UnpackWiiuNetBlobToPadInput(step.slots[static_cast<size_t>(s)],
				                            m_cfg.mode, m_cfg.gcMode,
				                            op.inputs[static_cast<size_t>(s)],
				                            op.gcInputs[static_cast<size_t>(s)]);
			}
			outOps.push_back(op);
		}
		return !outOps.empty();
	}

	void WiiuNetAdapter::SubmitFrameChecksum(int32_t frame, uint64_t stateHash, uint32_t gameplayCrc, uint64_t nowUs) noexcept
	{
		if (!m_connected.load(std::memory_order_acquire))
			return;
		m_session.record_confirmed_checksum(frame, stateHash, gameplayCrc);
		FlushOutbox(nowUs);
	}

	bool WiiuNetAdapter::ResetForNextMatchPreserveTransport(uint32_t nextMatchIndex, uint64_t nextMatchSeed, bool /*isSaltyRunback*/) noexcept
	{
		if (!m_transport.is_open())
			return false;
		m_matchIndex = nextMatchIndex;
		m_cfg.localSessionSeed = nextMatchSeed;
		m_handshake.negotiated_session_seed = nextMatchSeed;
		m_handshake.has_session_seed = true;

		wiiunet::SessionConfig scfg = m_session.config();
		scfg.local_delay = std::clamp(m_cfg.localDelay, 0, wiiunet::kMaxLocalDelay);
		m_session.reset(scfg);
		for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
		{
			if (s != m_cfg.localSlot)
				m_session.set_peer_capabilities(s, m_handshake.peer_caps[static_cast<size_t>(s)]);
		}

		m_lastSentLocal = wiiunet::InputBlob{};
		m_lastEarlyPayload = wiiunet::InputBlob{};
		m_earlyThrottle.configure(InputSizeBytes(), ActiveClassifier());
		m_earlyThrottle.reset_frame(0, m_lastSentLocal.data.data());
		m_earlyDamper.reset();
		m_earlySeq = 0u;
		m_hasLastEarly = false;
		m_framesSimulated = 0u;
		m_frame0BarrierPending = false;
		m_stallStartUs.store(0u, std::memory_order_release);
		m_stallWaits = 0u;
		m_suggestionsSent = 0u;
		m_rxSetupActions.clear();
		ClearCachedBarrierAck();
		m_nextFrameWallUs = NowUs();
		m_stopRequested.store(false, std::memory_order_release);
		m_disconnected.store(false, std::memory_order_release);
		m_connected.store(true, std::memory_order_release);
		return true;
	}

	bool WiiuNetAdapter::UpdateLocalDelayBeforeStart(int delay) noexcept
	{
		const int clamped = std::clamp(delay, 0, wiiunet::kMaxLocalDelay);
		m_cfg.localDelay = clamped;
		if (!m_connected.load(std::memory_order_acquire))
			return true;
		if (m_framesSimulated > 0u || m_session.all_remote_peers_confirmed_frame(0))
			return false;
		wiiunet::SessionConfig scfg = m_session.config();
		if (scfg.local_delay == clamped)
			return true;
		scfg.local_delay = clamped;
		m_session.reset(scfg);
		for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
		{
			if (s != m_cfg.localSlot)
				m_session.set_peer_capabilities(s, m_handshake.peer_caps[static_cast<size_t>(s)]);
		}
		return true;
	}

	bool WiiuNetAdapter::SendGameSetupAction(uint8_t actionKind,
	                                         uint8_t targetSlot,
	                                         std::span<const uint8_t> payload,
	                                         uint32_t matchIndex,
	                                         uint64_t nowUs,
	                                         uint32_t setupSeq) noexcept
	{
		if (!m_transport.is_open() || payload.size() > wiiunet::kMaxGameSetupActionPayloadBytes)
			return false;
		wiiunet::WirePacket wp{};
		wp.type = wiiunet::PacketType::kGameSetupAction;
		wp.session_id = m_cfg.sessionId;
		wp.sender_slot = static_cast<uint8_t>(m_cfg.localSlot);
		wp.seq = ++m_setupActionSeq;
		wp.setup_seq = (setupSeq != 0u) ? setupSeq : wp.seq;
		wp.setup_match_index = matchIndex;
		wp.setup_action_kind = actionKind;
		wp.setup_target_slot = targetSlot;
		wp.setup_payload_len = static_cast<uint16_t>(payload.size());
		if (!payload.empty())
			std::memcpy(wp.setup_payload.data(), payload.data(), payload.size());

		std::array<uint8_t, wiiunet::kMaxDatagramBytes> buf{};
		size_t outLen = 0u;
		if (!wiiunet::encode_wire_packet(wp, buf, outLen, InputSizeBytes()))
			return false;

		bool sentAny = false;
		for (const auto& ep : m_cfg.peers)
		{
			if (ep.slot >= 0 && ep.slot != m_cfg.localSlot)
			{
				if (m_transport.send_to_slot(ep.slot, buf.data(), outLen, nowUs))
					sentAny = true;
			}
		}
		m_transport.flush_outgoing(nowUs);
		return sentAny;
	}

	bool WiiuNetAdapter::SendRawWirePacketToSlot(int targetSlot, const wiiunet::WirePacket& wp, uint64_t nowUs) noexcept
	{
		if (!m_transport.is_open() || targetSlot < 0 || targetSlot == m_cfg.localSlot)
			return false;
		std::array<uint8_t, wiiunet::kMaxDatagramBytes> buf{};
		size_t outLen = 0u;
		if (!wiiunet::encode_wire_packet(wp, buf, outLen, InputSizeBytes()))
			return false;
		const bool ok = m_transport.send_to_slot(targetSlot, buf.data(), outLen, nowUs, true);
		m_transport.flush_outgoing(nowUs);
		return ok;
	}

	bool WiiuNetAdapter::SendRawWirePacketBroadcast(const wiiunet::WirePacket& wp, uint64_t nowUs) noexcept
	{
		if (!m_transport.is_open())
			return false;
		std::array<uint8_t, wiiunet::kMaxDatagramBytes> buf{};
		size_t outLen = 0u;
		if (!wiiunet::encode_wire_packet(wp, buf, outLen, InputSizeBytes()))
			return false;
		bool sentAny = false;
		for (const auto& ep : m_cfg.peers)
		{
			if (ep.slot >= 0 && ep.slot != m_cfg.localSlot)
			{
				if (m_transport.send_to_slot(ep.slot, buf.data(), outLen, nowUs, true))
					sentAny = true;
			}
		}
		m_transport.flush_outgoing(nowUs);
		return sentAny;
	}

	bool WiiuNetAdapter::RecvRawWirePacket(wiiunet::WirePacket& outPkt, int& outFromSlot, uint64_t nowUs) noexcept
	{
		outFromSlot = -1;
		if (!m_transport.is_open())
			return false;
		uint8_t rxBuf[wiiunet::kMaxDatagramBytes];
		size_t rxLen = 0u;
		while (m_transport.recv_packet_into(rxBuf, sizeof(rxBuf), rxLen, &outFromSlot))
		{
			const uint8_t localCaps = static_cast<uint8_t>(
				(m_cfg.enableCompression ? wiiunet::kWireFlagCapXorRle : 0u) |
				(m_cfg.enableBundling ? wiiunet::kWireFlagCapBundle : 0u) |
				(m_cfg.enableEarlyPiggyback ? wiiunet::kWireFlagCapEarlyPiggyback : 0u));
			m_transport.maybe_reply_late_handshake(
				rxBuf, rxLen,
				m_cfg.sessionId, m_cfg.localSlot, m_cfg.numPlayers,
				m_cfg.localDelay, std::clamp(m_cfg.maxRollback, 1, wiiunet::kMaxRollbackFrames),
				m_cfg.contentManifestHash, nowUs, localCaps,
				m_handshake.negotiated_session_seed, outFromSlot);
			wiiunet::WirePacket wp{};
			if (wiiunet::decode_wire_packet(std::span<const uint8_t>(rxBuf, rxLen), wp, InputSizeBytes(), ActiveClassifier()))
			{
				outPkt = wp;
				return true;
			}
		}
		return false;
	}

	bool WiiuNetAdapter::WaitReadable(int timeoutMs) noexcept
	{
		return m_transport.is_open() && m_transport.wait_readable(timeoutMs);
	}

	void WiiuNetAdapter::SetCachedBarrierAck(uint32_t setupSeq,
	                                         uint32_t matchIndex,
	                                         const std::array<uint8_t, 32>& setupKey,
	                                         uint32_t simVersion) noexcept
	{
		wiiunet::WirePacket ack{};
		ack.type = wiiunet::PacketType::kSetupBarrierAck;
		ack.session_id = m_cfg.sessionId;
		ack.sender_slot = static_cast<uint8_t>(m_cfg.localSlot);
		ack.seq = ++m_setupActionSeq;
		ack.setup_seq = setupSeq;
		ack.setup_match_index = matchIndex;
		ack.barrier_status = 0u;
		ack.sim_version = simVersion;
		size_t len = 0u;
		if (wiiunet::encode_wire_packet(ack, m_cachedBarrierAckBuf, len, InputSizeBytes()))
		{
			m_hasCachedBarrierAck = true;
			m_cachedBarrierSetupSeq = setupSeq;
			m_cachedBarrierMatchIndex = matchIndex;
			m_cachedBarrierSetupKey = setupKey;
			m_cachedBarrierAckLen = len;
		}
	}

	void WiiuNetAdapter::ClearCachedBarrierAck() noexcept
	{
		m_hasCachedBarrierAck = false;
		m_cachedBarrierAckLen = 0u;
	}

	void WiiuNetAdapter::PreparePreservedTransportForFrame0() noexcept
	{
		m_nextFrameWallUs = NowUs();
		m_frame0BarrierPending = true;
		m_disconnected.store(false, std::memory_order_release);
		m_stopRequested.store(false, std::memory_order_release);
	}

	size_t WiiuNetAdapter::DrainReceivedSetupActions(std::vector<ReceivedSetupAction>& out)
	{
		out.clear();
		if (m_rxSetupActions.empty())
			return 0u;
		out.swap(m_rxSetupActions);
		return out.size();
	}

	const wiiunet::AppBlob& WiiuNetAdapter::PeerAppBlob(int slot) const noexcept
	{
		static const wiiunet::AppBlob kEmpty{};
		if (slot < 0 || slot >= wiiunet::kMaxPlayers)
			return kEmpty;
		return m_handshake.peer_app_blobs[static_cast<size_t>(slot)];
	}

	bool WiiuNetAdapter::GetConfirmedFrameButtons(int32_t frame, std::array<uint16_t, 8>& outButtons) const noexcept
	{
		outButtons.fill(0u);
		wiiunet::FrameInputBlobs blobs{};
		if (!m_session.get_confirmed_frame_inputs(frame, blobs))
			return false;
		const int n = std::min(m_cfg.numPlayers, wiiunet::kMaxPlayers);
		for (int s = 0; s < n; ++s)
		{
			if (m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad)
			{
				const auto pad = wiiunet::smash4::unpack_smash4_blob(blobs.slots[static_cast<size_t>(s)]);
				outButtons[static_cast<size_t>(s)] = pad.buttons;
			}
			else
			{
				PadInput pad{};
				GameCube::PadStatus gc{};
				UnpackWiiuNetBlobToPadInput(blobs.slots[static_cast<size_t>(s)], m_cfg.mode, m_cfg.gcMode, pad, gc);
				outButtons[static_cast<size_t>(s)] = static_cast<uint16_t>(gc.buttons & 0x0FFFu);
			}
		}
		return true;
	}

	bool WiiuNetAdapter::GetConfirmedFramePads(int32_t frame,
	                                           std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers>& outPads,
	                                           std::array<uint8_t, wiiunet::kMaxPlayers>& outFlags,
	                                           uint32_t& outInputCrc) const noexcept
	{
		outPads.fill(wiiunet::smash4::Smash4Pad{});
		outFlags.fill(0u);
		outInputCrc = 0u;
		wiiunet::FrameInputBlobs blobs{};
		if (!m_session.get_confirmed_frame_inputs(frame, blobs))
			return false;
		const int n = std::clamp(m_cfg.numPlayers, 1, wiiunet::kMaxPlayers);
		uint32_t inCrc = 0u;
		for (int s = 0; s < n; ++s)
		{
			const auto& blob = blobs.slots[static_cast<size_t>(s)];
			wiiunet::smash4::Smash4Pad pad{};
			if (m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad)
			{
				pad = wiiunet::smash4::unpack_smash4_blob(blob);
			}
			else
			{
				PadInput pi{};
				GameCube::PadStatus gc{};
				UnpackWiiuNetBlobToPadInput(blob, m_cfg.mode, m_cfg.gcMode, pi, gc);
				pad.buttons = static_cast<uint16_t>(gc.buttons & 0x0FFFu);
				wiiunet::smash4::retail_clamp_stick_circle(gc.stickX, gc.stickY,
				                                           wiiunet::smash4::kStickDeadzone, wiiunet::smash4::kStickMax,
				                                           pad.sx, pad.sy);
				wiiunet::smash4::retail_clamp_stick_circle(gc.cStickX, gc.cStickY,
				                                           wiiunet::smash4::kSubstickDeadzone, wiiunet::smash4::kSubstickMax,
				                                           pad.cx, pad.cy);
				pad.tl = wiiunet::smash4::retail_clamp_trigger(gc.triggerL);
				pad.tr = wiiunet::smash4::retail_clamp_trigger(gc.triggerR);
			}
			outPads[static_cast<size_t>(s)] = pad;
			outFlags[static_cast<size_t>(s)] = blob.flags;
			uint8_t raw[wiiunet::smash4::kSmash4WireStride]{};
			wiiunet::smash4::pack_smash4_pad(pad, raw);
			raw[wiiunet::smash4::kSmash4InputSize] = blob.flags;
			inCrc = wiiunet::crc32(raw, sizeof(raw), inCrc);
		}
		outInputCrc = inCrc;
		return true;
	}

	uint64_t WiiuNetAdapter::CurrentStallMs() const noexcept
	{
		const uint64_t startUs = m_stallStartUs.load(std::memory_order_acquire);
		if (startUs == 0u)
			return 0u;
		const uint64_t nowUs = NowUs();
		return (nowUs > startUs) ? ((nowUs - startUs) / 1000ull) : 0u;
	}

	WiiuNetAdapterStats WiiuNetAdapter::AdapterStats() const noexcept
	{
		const auto ss = m_session.stats();
		const auto ts = m_transport.stats();
		WiiuNetAdapterStats out{};
		out.framesSimulated = m_framesSimulated;
		out.rollbacksTriggered = ss.total_rollbacks;
		out.rollbackFramesTotal = ss.total_resim_frames;
		out.maxRollbackDepth = ss.max_rollback_depth;
		out.stallWaits = m_stallWaits + ss.total_stalls;
		out.packetsSent = ts.datagrams_tx;
		out.packetsReceived = ts.datagrams_rx;
		out.suggestionsSent = m_suggestionsSent;
		out.suggestionsReceived = ss.early_piggyback_packets_rx;
		for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
		{
			if (s != m_cfg.localSlot)
				out.suggestionsReceived += ss.peers[static_cast<size_t>(s)].early_predictions_used;
		}
		out.desyncsDetected = m_session.desync_info().detected ? 1u : 0u;
		return out;
	}
}
