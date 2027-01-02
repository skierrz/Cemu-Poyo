#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"

#include "wiiunet/udp_socket.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "smash4_online/kpad_codec.h"
#include "wiiunet/crc32.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace Rollback
{
	namespace
	{
		struct LastWiiuNetDesyncDiagStore
		{
			std::mutex mtx;
			int32_t desyncFrame = -1;
			int32_t desyncPeerSlot = -1;
			bool hasDesyncFrame = false;
			bool hasRemoteDesyncAbort = false;
			int32_t remoteDesyncAbortFrame = -1;
			int32_t remoteDesyncAbortPeerSlot = -1;
			bool hasRemoteLrasAbort = false;
			int32_t remoteLrasAbortFrame = -1;
			int32_t remoteLrasAbortPeerSlot = -1;
			std::array<DesyncDigestV2Summary, wiiunet::kMaxPlayers> remoteDigestsBySlot{};
			std::array<bool, wiiunet::kMaxPlayers> hasRemoteDigestBySlot{};
			int32_t lastRemoteDigestSlot = -1;
		};

		std::atomic<double> g_activeSlowPaceRate{ 1.0 };

		LastWiiuNetDesyncDiagStore& DesyncDiagStore() noexcept
		{
			static LastWiiuNetDesyncDiagStore s_store{};
			return s_store;
		}

		void RecordLatchedDesyncInfo(int32_t frame, int32_t peerSlot) noexcept
		{
			if (frame < 0)
				return;
			auto& st = DesyncDiagStore();
			std::lock_guard lk(st.mtx);
			if (!st.hasDesyncFrame)
			{
				st.desyncFrame = frame;
				st.desyncPeerSlot = (peerSlot >= 0 && peerSlot < wiiunet::kMaxPlayers) ? peerSlot : -1;
				st.hasDesyncFrame = true;
			}
			else if (st.desyncPeerSlot < 0 && peerSlot >= 0 && peerSlot < wiiunet::kMaxPlayers)
			{
				st.desyncPeerSlot = peerSlot;
			}
		}

		void RecordRemoteDesyncAbort(int32_t fromSlot, int32_t frame) noexcept
		{
			if (fromSlot < 0 || fromSlot >= wiiunet::kMaxPlayers || frame < 0)
				return;
			auto& st = DesyncDiagStore();
			std::lock_guard lk(st.mtx);
			if (!st.hasRemoteDesyncAbort)
			{
				st.hasRemoteDesyncAbort = true;
				st.remoteDesyncAbortFrame = frame;
				st.remoteDesyncAbortPeerSlot = fromSlot;
			}
		}

		void RecordRemoteLrasAbort(int32_t fromSlot, int32_t frame) noexcept
		{
			if (fromSlot < 0 || fromSlot >= wiiunet::kMaxPlayers || frame < 0)
				return;
			auto& st = DesyncDiagStore();
			std::lock_guard lk(st.mtx);
			if (!st.hasRemoteLrasAbort)
			{
				st.hasRemoteLrasAbort = true;
				st.remoteLrasAbortFrame = frame;
				st.remoteLrasAbortPeerSlot = fromSlot;
			}
		}

		void RecordRemoteDesyncDigest(int32_t fromSlot, const DesyncDigestV2Summary& digest) noexcept
		{
			if (!digest.valid || fromSlot < 0 || fromSlot >= wiiunet::kMaxPlayers)
				return;
			DesyncDigestV2Summary stamped = digest;
			stamped.peerSlot = fromSlot;
			const size_t idx = static_cast<size_t>(fromSlot);
			auto& st = DesyncDiagStore();
			std::lock_guard lk(st.mtx);
			if (!st.hasRemoteDigestBySlot[idx] || !st.hasDesyncFrame || stamped.frame == st.desyncFrame)
			{
				st.remoteDigestsBySlot[idx] = stamped;
				st.hasRemoteDigestBySlot[idx] = true;
				st.lastRemoteDigestSlot = fromSlot;
			}
		}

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
			return Rollback::MapVpadButtonsToGcWithRouting(
				vpadBits, Rollback::GetActiveMappedShoulderRouting());
		}

		uint32_t MapSmash4HpadToVpadButtons(uint16_t hpadBits) noexcept
		{
			return Rollback::MapGcButtonsToVpadDefault(hpadBits);
		}
		inline float SanitizeFiniteFloat(float v, float lo, float hi) noexcept
		{
			return std::isfinite(v) ? std::clamp(v, lo, hi) : 0.0f;
		}

		bool EnvFlagTruthy(const char* name) noexcept
		{
			if (!name || !name[0])
				return false;
			std::string val;
#if defined(_WIN32)
			char* raw = nullptr;
			size_t len = 0u;
			if (_dupenv_s(&raw, &len, name) != 0 || !raw)
				return false;
			val.assign(raw);
			std::free(raw);
#else
			const char* raw = std::getenv(name);
			if (!raw)
				return false;
			val.assign(raw);
#endif
			size_t b = 0u;
			size_t e = val.size();
			while (b < e && (val[b] == ' ' || val[b] == '\t' || val[b] == '\r' || val[b] == '\n'))
				++b;
			while (e > b && (val[e - 1u] == ' ' || val[e - 1u] == '\t' || val[e - 1u] == '\r' || val[e - 1u] == '\n'))
				--e;
			std::string lower;
			lower.reserve(e - b);
			for (size_t i = b; i < e; ++i)
			{
				const char c = val[i];
				lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
			}
			return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
		}

		bool IsLoopbackBindEnvRequested() noexcept
		{
			return EnvFlagTruthy("FORGLORY_LOOPBACK_BIND") ||
			       EnvFlagTruthy("FOURGLORY_LOOPBACK_BIND") ||
			       EnvFlagTruthy("SM4SHNET_LOOPBACK_BIND");
		}

		bool IsLoopbackIpv4Dotted(const std::string& s) noexcept
		{
			unsigned octets[4] = {0u, 0u, 0u, 0u};
			int idx = 0;
			size_t i = 0u;
			const size_t n = s.size();
			while (idx < 4)
			{
				if (i >= n || s[i] < '0' || s[i] > '9')
					return false;
				unsigned val = 0u;
				int digits = 0;
				while (i < n && s[i] >= '0' && s[i] <= '9')
				{
					val = val * 10u + static_cast<unsigned>(s[i] - '0');
					if (val > 255u)
						return false;
					++i;
					++digits;
					if (digits > 3)
						return false;
				}
				octets[idx++] = val;
				if (idx < 4)
				{
					if (i >= n || s[i] != '.')
						return false;
					++i;
				}
			}
			return i == n && octets[0] == 127u;
		}

		bool IsLoopbackHostString(const std::string& rawHost) noexcept
		{
			size_t b = 0u;
			size_t e = rawHost.size();
			while (b < e && (rawHost[b] == ' ' || rawHost[b] == '\t' || rawHost[b] == '\r' || rawHost[b] == '\n'))
				++b;
			while (e > b && (rawHost[e - 1u] == ' ' || rawHost[e - 1u] == '\t' || rawHost[e - 1u] == '\r' || rawHost[e - 1u] == '\n'))
				--e;
			if (b >= e)
				return false;
			if ((e - b) >= 2u && rawHost[b] == '[' && rawHost[e - 1u] == ']')
			{
				++b;
				--e;
			}
			std::string s;
			s.reserve(e - b);
			for (size_t i = b; i < e; ++i)
			{
				const char c = rawHost[i];
				s.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
			}
			if (s == "localhost" || s == "::1" || s == "0:0:0:0:0:0:0:1")
				return true;
			if (s.rfind("::ffff:", 0) == 0)
				return IsLoopbackIpv4Dotted(s.substr(7u));
			return IsLoopbackIpv4Dotted(s);
		}

		std::atomic<bool> g_localGcTriggerFixEffective{ false };
		std::atomic<uint8_t> g_localGcTriggerFixThreshold{ wiiunet::smash4::kTriggerLine };
		std::atomic<uint8_t> g_localRectangleProfile{ 0xFFu }; // 0xFF = lazy-init from FORGLORY_RECTANGLE_MODE
		std::atomic<uint8_t> g_localRectanglePplusTauntShield{ 0xFFu }; // 0xFF = lazy-init from FORGLORY_RECTANGLE_PPLUS_TAUNT_SHIELD
	}

	void ResetLastWiiuNetDesyncDiagnostics() noexcept
	{
		auto& st = DesyncDiagStore();
		std::lock_guard lk(st.mtx);
		st.desyncFrame = -1;
		st.desyncPeerSlot = -1;
		st.hasDesyncFrame = false;
		st.hasRemoteDesyncAbort = false;
		st.remoteDesyncAbortFrame = -1;
		st.remoteDesyncAbortPeerSlot = -1;
		st.hasRemoteLrasAbort = false;
		st.remoteLrasAbortFrame = -1;
		st.remoteLrasAbortPeerSlot = -1;
		st.remoteDigestsBySlot.fill(DesyncDigestV2Summary{});
		st.hasRemoteDigestBySlot.fill(false);
		st.lastRemoteDigestSlot = -1;
	}

	bool GetLastWiiuNetRemoteDesyncAbort(int32_t& frameOut, int32_t& peerSlotOut) noexcept
	{
		auto& st = DesyncDiagStore();
		std::lock_guard lk(st.mtx);
		if (!st.hasRemoteDesyncAbort || st.remoteDesyncAbortFrame < 0)
			return false;
		frameOut = st.remoteDesyncAbortFrame;
		peerSlotOut = st.remoteDesyncAbortPeerSlot;
		return true;
	}

	void RecordWiiuNetRemoteDesyncAbortForTest(int32_t fromSlot, int32_t frame) noexcept
	{
		RecordRemoteDesyncAbort(fromSlot, frame);
	}

	bool GetLastWiiuNetRemoteLrasAbort(int32_t& frameOut, int32_t& peerSlotOut) noexcept
	{
		auto& st = DesyncDiagStore();
		std::lock_guard lk(st.mtx);
		if (!st.hasRemoteLrasAbort || st.remoteLrasAbortFrame < 0)
			return false;
		frameOut = st.remoteLrasAbortFrame;
		peerSlotOut = st.remoteLrasAbortPeerSlot;
		return true;
	}

	void RecordWiiuNetRemoteLrasAbortForTest(int32_t fromSlot, int32_t frame) noexcept
	{
		RecordRemoteLrasAbort(fromSlot, frame);
	}

	bool GetLastWiiuNetDesyncFrame(int32_t& frameOut) noexcept
	{
		auto& st = DesyncDiagStore();
		std::lock_guard lk(st.mtx);
		if (!st.hasDesyncFrame || st.desyncFrame < 0)
			return false;
		frameOut = st.desyncFrame;
		return true;
	}

	bool GetLastWiiuNetDesyncPeerSlot(int32_t& peerSlotOut) noexcept
	{
		auto& st = DesyncDiagStore();
		std::lock_guard lk(st.mtx);
		if (!st.hasDesyncFrame || st.desyncPeerSlot < 0)
			return false;
		peerSlotOut = st.desyncPeerSlot;
		return true;
	}

	bool GetLastWiiuNetRemoteDesyncDigestForPeer(int32_t peerSlot, DesyncDigestV2Summary& out) noexcept
	{
		if (peerSlot < 0 || peerSlot >= wiiunet::kMaxPlayers)
			return false;
		auto& st = DesyncDiagStore();
		std::lock_guard lk(st.mtx);
		const size_t idx = static_cast<size_t>(peerSlot);
		if (!st.hasRemoteDigestBySlot[idx] || !st.remoteDigestsBySlot[idx].valid)
			return false;
		out = st.remoteDigestsBySlot[idx];
		return true;
	}

	bool GetLastWiiuNetRemoteDesyncDigest(DesyncDigestV2Summary& out) noexcept
	{
		auto& st = DesyncDiagStore();
		std::lock_guard lk(st.mtx);
		// When a desync peer slot is latched (especially 3P-8P rooms), strictly return ONLY
		// that divergent peer's digest so a matching peer's 0xFF broadcast never masks it.
		if (st.hasDesyncFrame && st.desyncPeerSlot >= 0 && st.desyncPeerSlot < wiiunet::kMaxPlayers)
		{
			const size_t idx = static_cast<size_t>(st.desyncPeerSlot);
			if (!st.hasRemoteDigestBySlot[idx] || !st.remoteDigestsBySlot[idx].valid)
				return false;
			out = st.remoteDigestsBySlot[idx];
			return true;
		}
		if (st.lastRemoteDigestSlot >= 0 && st.lastRemoteDigestSlot < wiiunet::kMaxPlayers)
		{
			const size_t idx = static_cast<size_t>(st.lastRemoteDigestSlot);
			if (st.hasRemoteDigestBySlot[idx] && st.remoteDigestsBySlot[idx].valid)
			{
				out = st.remoteDigestsBySlot[idx];
				return true;
			}
		}
		return false;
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
		if (ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			return false;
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
		if (ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			return false;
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

	namespace
	{
		uint16_t FallbackVpadButtonsToWpadMask(uint32_t vpadButtons, uint8_t slotPadType) noexcept
		{
			const bool isNunchuk = (slotPadType == static_cast<uint8_t>(smash4_online::PadType::kNunchuk));
			uint16_t w = 0u;
			if (isNunchuk)
			{
				if (vpadButtons & 0x8000u) w |= smash4_online::kWpadBtnA;
				if (vpadButtons & 0x4000u) w |= smash4_online::kWpadBtnB;
				if (vpadButtons & 0x2000u) w |= smash4_online::kWpadBtnC;
				if (vpadButtons & 0x1000u) w |= smash4_online::kWpadBtn2;
				if (vpadButtons & 0x0020u) w |= smash4_online::kWpadBtnZ;
				if (vpadButtons & (0x0010u | 0x0040u)) w |= smash4_online::kWpadBtn1;
				if (vpadButtons & 0x0008u) w |= smash4_online::kWpadBtnPlus;
				if (vpadButtons & 0x0004u) w |= smash4_online::kWpadBtnMinus;
				if (vpadButtons & 0x0200u) w |= smash4_online::kWpadBtnUp;
				if (vpadButtons & 0x0100u) w |= smash4_online::kWpadBtnDown;
				if (vpadButtons & 0x0800u) w |= smash4_online::kWpadBtnLeft;
				if (vpadButtons & 0x0400u) w |= smash4_online::kWpadBtnRight;
			}
			else
			{
				if (vpadButtons & 0x8000u) w |= smash4_online::kWpadBtn2;
				if (vpadButtons & 0x4000u) w |= smash4_online::kWpadBtn1;
				if (vpadButtons & 0x0020u) w |= smash4_online::kWpadBtnB;
				if (vpadButtons & (0x0010u | 0x0040u)) w |= smash4_online::kWpadBtnA;
				if (vpadButtons & 0x0008u) w |= smash4_online::kWpadBtnPlus;
				if (vpadButtons & 0x0004u) w |= smash4_online::kWpadBtnMinus;
				if (vpadButtons & 0x0200u) w |= smash4_online::kWpadBtnRight;
				if (vpadButtons & 0x0100u) w |= smash4_online::kWpadBtnLeft;
				if (vpadButtons & 0x0800u) w |= smash4_online::kWpadBtnUp;
				if (vpadButtons & 0x0400u) w |= smash4_online::kWpadBtnDown;
			}
			return w;
		}
	} // namespace

	wiiunet::InputBlob PackPadInputToWiiuNetBlobForPadType(const PadInput& in,
	                                                       WiiuNetWireMode mode,
	                                                       bool gcMode,
	                                                       uint8_t slotPadType) noexcept
	{
		if (mode == WiiuNetWireMode::Smash4CrossplayHpad &&
		    smash4_online::is_native_kpad_pad_type_u8(slotPadType))
		{
			smash4_online::Smash4Kpad kpad{};
			if (in.hasRawKpad)
			{
				kpad.wpad_hold = in.kpadHold;
				kpad.fs_sx = smash4_online::quantize_kpad_fs_stick(in.kpadFsStickX);
				kpad.fs_sy = smash4_online::quantize_kpad_fs_stick(in.kpadFsStickY);
				kpad.acc_speed_q8 = smash4_online::quantize_kpad_acc_speed(in.kpadAccSpeed);
				kpad.acc_x_q7 = smash4_online::quantize_kpad_acc_axis(in.kpadAccX);
				kpad.acc_y_q7 = smash4_online::quantize_kpad_acc_axis(in.kpadAccY);
				kpad.acc_vert_x_q7 = smash4_online::quantize_kpad_acc_vert_x(in.kpadAccVertX);
			}
			else
			{
				kpad.wpad_hold = FallbackVpadButtonsToWpadMask(in.buttons, slotPadType);
				kpad.fs_sx = smash4_online::quantize_kpad_fs_stick(in.lx);
				kpad.fs_sy = smash4_online::quantize_kpad_fs_stick(in.ly);
			}
			smash4_online::canonicalize_smash4_kpad(
				kpad, static_cast<smash4_online::PadType>(slotPadType));
			return smash4_online::pack_smash4_kpad_blob(kpad, wiiunet::kInputFlagConnected);
		}
		return PackPadInputToWiiuNetBlob(in, mode, gcMode);
	}

	void UnpackWiiuNetBlobToPadInputForPadType(const wiiunet::InputBlob& blob,
	                                           WiiuNetWireMode mode,
	                                           bool gcMode,
	                                           uint8_t slotPadType,
	                                           PadInput& outPad,
	                                           GameCube::PadStatus& outGc) noexcept
	{
		if (mode == WiiuNetWireMode::Smash4CrossplayHpad &&
		    smash4_online::is_native_kpad_pad_type_u8(slotPadType))
		{
			outPad = PadInput{};
			outGc = GameCube::PadStatus::Neutral();
			smash4_online::Smash4Kpad kpad = smash4_online::unpack_smash4_kpad_blob(blob);
			smash4_online::canonicalize_smash4_kpad(
				kpad, static_cast<smash4_online::PadType>(slotPadType));
			outPad.hasRawKpad = true;
			outPad.kpadDevType = (slotPadType == static_cast<uint8_t>(smash4_online::PadType::kNunchuk))
				? smash4_online::kWpadDevFreestyle
				: smash4_online::kWpadDevCore;
			outPad.kpadHold = kpad.wpad_hold;
			outPad.kpadFsStickX = smash4_online::dequantize_kpad_fs_stick(kpad.fs_sx);
			outPad.kpadFsStickY = smash4_online::dequantize_kpad_fs_stick(kpad.fs_sy);
			outPad.kpadAccSpeed = smash4_online::dequantize_kpad_acc_speed(kpad.acc_speed_q8);
			outPad.kpadAccX = smash4_online::dequantize_kpad_acc_axis(kpad.acc_x_q7);
			outPad.kpadAccY = smash4_online::dequantize_kpad_acc_axis(kpad.acc_y_q7);
			outPad.kpadAccVertX = smash4_online::dequantize_kpad_acc_vert_x(kpad.acc_vert_x_q7);
			outPad.lx = outPad.kpadFsStickX;
			outPad.ly = outPad.kpadFsStickY;
			return;
		}
		UnpackWiiuNetBlobToPadInput(blob, mode, gcMode, outPad, outGc);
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
				if ((pad.buttons & wiiunet::smash4::kBtnL) != 0u && pad.tl < wiiunet::smash4::kTriggerMax)
					pad.tl = wiiunet::smash4::kTriggerMax;
				if ((pad.buttons & wiiunet::smash4::kBtnR) != 0u && pad.tr < wiiunet::smash4::kTriggerMax)
					pad.tr = wiiunet::smash4::kTriggerMax;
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

	uint8_t WiiuNetAdapter::SlotPadType(int slot) const noexcept
	{
		if (slot < 0 || slot >= wiiunet::kMaxPlayers)
			return static_cast<uint8_t>(smash4_online::PadType::kGcc);
		return m_cfg.slotPadTypes[static_cast<size_t>(slot)];
	}

	const wiiunet::InputClassifierVTable* WiiuNetAdapter::ActiveClassifier() const noexcept
	{
		if (m_cfg.mode != WiiuNetWireMode::Smash4CrossplayHpad)
			return &wiiunet::smash4::generic_vpad_classifier();
		const int n = std::clamp(m_cfg.numPlayers, 1, wiiunet::kMaxPlayers);
		int kpadCount = 0;
		for (int s = 0; s < n; ++s)
		{
			if (smash4_online::is_native_kpad_pad_type_u8(m_cfg.slotPadTypes[static_cast<size_t>(s)]))
				++kpadCount;
		}
		if (kpadCount == 0)
			return &wiiunet::smash4::smash4_hpad_classifier();
		if (kpadCount == n)
			return &smash4_online::smash4_kpad_classifier();
		return &smash4_online::smash4_mixed_neutral_classifier();
	}

	const wiiunet::InputClassifierVTable* WiiuNetAdapter::LocalEarlyClassifier() const noexcept
	{
		if (m_cfg.mode != WiiuNetWireMode::Smash4CrossplayHpad)
			return &wiiunet::smash4::generic_vpad_classifier();
		if (smash4_online::is_native_kpad_pad_type_u8(SlotPadType(m_cfg.localSlot)))
			return &smash4_online::smash4_kpad_classifier();
		return &wiiunet::smash4::smash4_hpad_classifier();
	}

	std::string ResolveEffectiveBindHost(const WiiuNetConfig& cfg)
	{
		size_t b = 0u;
		size_t e = cfg.bindHost.size();
		while (b < e && (cfg.bindHost[b] == ' ' || cfg.bindHost[b] == '\t'))
			++b;
		while (e > b && (cfg.bindHost[e - 1u] == ' ' || cfg.bindHost[e - 1u] == '\t'))
			--e;
		const std::string trimmed = cfg.bindHost.substr(b, e - b);
		if (!trimmed.empty() && trimmed != "0.0.0.0" && trimmed != "*")
			return trimmed;
		if (IsLoopbackBindEnvRequested())
			return "127.0.0.1";

		bool sawAnyEndpoint = false;
		bool allLoopback = true;
		auto inspectHost = [&](const std::string& host) noexcept {
			if (host.empty())
				return;
			sawAnyEndpoint = true;
			if (!IsLoopbackHostString(host))
				allLoopback = false;
		};

		if (cfg.relayPort != 0u)
			inspectHost(cfg.relayHost);
		for (const auto& ep : cfg.peers)
			inspectHost(ep.host);
		for (const auto& tgt : cfg.relayPeerTargets)
		{
			inspectHost(tgt.external_host);
			inspectHost(tgt.lan_host);
			inspectHost(tgt.ipv6_host);
		}
		if (sawAnyEndpoint && allLoopback)
			return "127.0.0.1";
		return "0.0.0.0";
	}

	uint64_t WiiuNetAdapter::BeginConnectAttempt() noexcept
	{
		const uint64_t gen = m_attemptGen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
		m_stopRequested.store(false, std::memory_order_release);
		return gen;
	}

	bool WiiuNetAdapter::IsAttemptCanceled(uint64_t attemptGen) const noexcept
	{
		if (m_stopRequested.load(std::memory_order_acquire))
			return true;
		if (attemptGen != 0u && m_canceledGen.load(std::memory_order_acquire) >= attemptGen)
			return true;
		return false;
	}

	void WiiuNetAdapter::RequestStop() noexcept
	{
		const uint64_t activeGen = m_attemptGen.load(std::memory_order_acquire);
		uint64_t prev = m_canceledGen.load(std::memory_order_acquire);
		while (prev < activeGen &&
		       !m_canceledGen.compare_exchange_weak(prev, activeGen, std::memory_order_acq_rel, std::memory_order_acquire))
		{
		}
		m_stopRequested.store(true, std::memory_order_release);
		m_earlyHookArmed.store(false, std::memory_order_release);
		m_pacingTimer.Cancel();
	}

	void WiiuNetAdapter::PublishSessionReady() noexcept
	{
		if (m_connected.load(std::memory_order_acquire) &&
		    !m_stopRequested.load(std::memory_order_acquire))
		{
			m_sessionReady.store(true, std::memory_order_release);
		}
	}

	bool WiiuNetAdapter::OpenSocket(const WiiuNetConfig& cfg, std::string& outErr, uint64_t attemptGen)
	{
		if (attemptGen != 0u && IsAttemptCanceled(attemptGen))
		{
			m_stopRequested.store(true, std::memory_order_release);
			outErr = "connection canceled";
			m_lastError = outErr;
			return false;
		}
		CloseSocketsForReopen(/*sendDisconnectBurst=*/false);
		m_cfg = cfg;
		if (attemptGen == 0u)
			m_stopRequested.store(false, std::memory_order_release);
		m_disconnected.store(false, std::memory_order_release);
		m_postMatchFastDetachTimedOut.store(false, std::memory_order_release);
		m_postMatchStallTimeoutUs.store(0u, std::memory_order_release);
		const auto ResolveManualPortFromEnvStandalone = []() noexcept -> uint16_t
		{
			static constexpr const char* kKeys[] = {
				"FORGLORY_MANUAL_PORT",
				"FOURGLORY_MANUAL_PORT",
				"SM4SHNET_MANUAL_PORT",
			};
			for (const char* key : kKeys)
			{
				std::string raw;
#if defined(_WIN32)
				char* buf = nullptr;
				size_t len = 0u;
				if (_dupenv_s(&buf, &len, key) == 0 && buf)
				{
					raw.assign(buf);
					std::free(buf);
				}
#else
				if (const char* v = std::getenv(key); v && v[0])
					raw.assign(v);
#endif
				if (raw.empty())
					continue;
				size_t b = 0u;
				size_t e = raw.size();
				while (b < e && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r' || raw[b] == '\n'))
					++b;
				while (e > b && (raw[e - 1u] == ' ' || raw[e - 1u] == '\t' || raw[e - 1u] == '\r' || raw[e - 1u] == '\n'))
					--e;
				const std::string trimmed = raw.substr(b, e - b);
				if (trimmed.empty() || trimmed.size() > 5u)
					return 0u;
				for (char c : trimmed)
				{
					if (c < '0' || c > '9')
						return 0u;
				}
				char* end = nullptr;
				const long long val = std::strtoll(trimmed.c_str(), &end, 10);
				if (end != trimmed.c_str() + trimmed.size() || val < 1024ll || val > 65535ll)
					return 0u;
				return static_cast<uint16_t>(val);
			}
			return 0u;
		};

		const auto IsLocalUdpPortAvailableStandalone = [](const std::string& bindHost,
		                                                  uint16_t port,
		                                                  int* outOsError) noexcept -> bool
		{
			if (outOsError)
				*outOsError = 0;
			if (port < 1024u)
				return false;
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s == wiiunet::udp::kBadSock)
			{
				if (outOsError)
				{
#if defined(_WIN32)
					*outOsError = ::WSAGetLastError();
#else
					*outOsError = errno;
#endif
				}
				return false;
			}
#if defined(_WIN32)
			const BOOL excl = TRUE;
			(void)::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
				reinterpret_cast<const char*>(&excl), sizeof(excl));
#endif
			sockaddr_in sa4{};
			sa4.sin_family = AF_INET;
			sa4.sin_port = htons(port);
			if (bindHost.empty() || bindHost == "0.0.0.0")
				sa4.sin_addr.s_addr = htonl(INADDR_ANY);
			else if (wiiunet::udp::is_localhost_name(bindHost))
				sa4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			else if (::inet_pton(AF_INET, bindHost.c_str(), &sa4.sin_addr) != 1)
				sa4.sin_addr.s_addr = htonl(INADDR_ANY);
			const int rc = ::bind(s, reinterpret_cast<const sockaddr*>(&sa4), sizeof(sa4));
			if (rc != 0 && outOsError)
			{
#if defined(_WIN32)
				*outOsError = ::WSAGetLastError();
#else
				*outOsError = errno;
#endif
			}
			wiiunet::udp::close_sock(s);
			return rc == 0;
		};

		m_lastError.clear();
		m_effectiveBindHost = ResolveEffectiveBindHost(m_cfg);
		const uint16_t envManualPort = !m_cfg.relayOnly ? ResolveManualPortFromEnvStandalone() : 0u;
		uint16_t effectiveListenPort = m_cfg.listenPort;
		if (effectiveListenPort == 0u && envManualPort != 0u)
			effectiveListenPort = envManualPort;
		const bool isManualPort = (effectiveListenPort != 0u && effectiveListenPort == envManualPort);
		m_requestedListenPort = effectiveListenPort;
		m_listenPortFellBackToEphemeral = false;
		if (isManualPort && !m_cfg.adoptedRelay)
		{
			int portErr = 0;
			if (!IsLocalUdpPortAvailableStandalone(m_effectiveBindHost, effectiveListenPort, &portErr))
			{
				m_listenPortFellBackToEphemeral = true;
				std::fprintf(stderr,
					"[4GloryNet] Manual UDP port %u is busy/unavailable (err=%d); "
					"falling back to automatic ephemeral port\n",
					static_cast<unsigned>(effectiveListenPort),
					portErr);
				effectiveListenPort = 0u;
			}
		}

		bool hasAnyDirectIpv6Target = false;
		if (!m_cfg.relayOnly)
		{
			for (const auto& tgt : m_cfg.relayPeerTargets)
			{
				if (tgt.slot != m_cfg.localSlot && !tgt.ipv6_host.empty() && tgt.ipv6_port != 0u)
				{
					hasAnyDirectIpv6Target = true;
					break;
				}
			}
		}

		const bool hasRelayEndpoint =
			(!m_cfg.relayHost.empty() && m_cfg.relayPort != 0u) || !m_cfg.backupRelays.empty();
		if (hasRelayEndpoint || hasAnyDirectIpv6Target || m_cfg.adoptedRelay)
		{
			wiiunet::RelayConfig rcfg{};
			rcfg.bind_host = m_effectiveBindHost;
			rcfg.external_port = effectiveListenPort;
			rcfg.relay_host = m_cfg.relayHost;
			rcfg.relay_port = m_cfg.relayPort;
			rcfg.relay_region = m_cfg.relayRegion;
			rcfg.backup_relays = m_cfg.backupRelays;
			rcfg.match_id = m_cfg.relayRoomId ? m_cfg.relayRoomId : m_cfg.sessionId;
			rcfg.relay_token = m_cfg.relayToken;
			rcfg.relay_expiry_s = m_cfg.relayExpiryS;
			rcfg.connect_token = (m_cfg.connectToken != 0u) ? m_cfg.connectToken : m_cfg.relayToken;
			rcfg.local_slot = m_cfg.localSlot;
			rcfg.num_players = std::clamp(m_cfg.numPlayers, 2, wiiunet::kMaxPlayers);
			rcfg.mm_observed_ipv4_be = m_cfg.relayOnly ? 0u : m_cfg.mmObservedIpv4Be;
			rcfg.mm_observed_port = m_cfg.relayOnly ? 0u : m_cfg.mmObservedPort;
			rcfg.peer_connect_tokens = m_cfg.peerConnectTokens;
			// Strict BrawlOnline #800/#990 separation: global carrier_changed_port_dslite is ONLY
			// for genuine DS-Lite AFTR (router_has_no_ipv4 && !mapped). Per-peer ConnectOrder (#990)
			// flows strictly on each RelayPeerTarget::hold_peer_first_v4 so 1 failed pair in a 3P/4P
			// room never freezes punches to unrelated peers!
			rcfg.carrier_changed_port_dslite = !m_cfg.relayOnly && m_cfg.carrierChangedPortDslite;
			rcfg.peer_first_wait_ms = m_cfg.peerFirstWaitMs;
			rcfg.pre_opened_router_us = m_cfg.relayOnly ? 0u : m_cfg.preOpenedRouterUs;
			rcfg.enable_upnp_natpmp = !m_cfg.relayOnly && m_cfg.enableUpnpNatpmp;
			rcfg.enable_low_ttl_opener = !m_cfg.relayOnly && m_cfg.enableLowTtlOpener;
			rcfg.enable_low_port_punch = !m_cfg.relayOnly && m_cfg.enableLowPortPunch;
			rcfg.enable_port_stride_prediction = !m_cfg.relayOnly && m_cfg.enablePortStridePrediction;
			rcfg.chosen_adapter = m_cfg.relayOnly ? std::nullopt : m_cfg.chosenAdapter;

			bool hasAnyDirectPeer = false;
			bool hasAnyIpv6Peer = false;
			bool anyPerPeerHoldSet = false;
			for (int s = 0; s < rcfg.num_players; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				wiiunet::RelayPeerTarget tgt{};
				tgt.slot = s;
				if (!m_cfg.relayOnly)
				{
					for (const auto& rich : m_cfg.relayPeerTargets)
					{
						if (rich.slot == s)
						{
							tgt = rich;
							tgt.slot = s;
							break;
						}
					}
					if (tgt.external_host.empty() || tgt.external_port == 0u)
					{
						for (const auto& ep : m_cfg.peers)
						{
							if (ep.slot == s && !ep.host.empty() && ep.port != 0u)
							{
								tgt.external_host = ep.host;
								tgt.external_port = ep.port;
								break;
							}
						}
					}
					if (tgt.hold_peer_first_v4)
						anyPerPeerHoldSet = true;
					if (!tgt.ipv6_host.empty() && tgt.ipv6_port != 0u)
						hasAnyIpv6Peer = true;
					if ((!tgt.external_host.empty() && tgt.external_port != 0u) ||
					    (!tgt.lan_host.empty() && tgt.lan_port != 0u) ||
					    (!tgt.ipv6_host.empty() && tgt.ipv6_port != 0u))
					{
						hasAnyDirectPeer = true;
					}
				}
				rcfg.peers.push_back(std::move(tgt));
			}
			// Legacy 2P-only fallback when a caller sets peerFirstHoldback without per-target flags.
			if (!m_cfg.relayOnly && m_cfg.peerFirstHoldback && !anyPerPeerHoldSet &&
			    rcfg.num_players == 2 && rcfg.peers.size() == 1u)
			{
				rcfg.peers[0].hold_peer_first_v4 = true;
			}

			if (!m_cfg.relayOnly)
			{
				rcfg.bind_host6 = m_cfg.bindHost6;
				if (rcfg.bind_host6.empty() && m_effectiveBindHost == "127.0.0.1" &&
				    (hasAnyIpv6Peer || m_cfg.externalPort6 != 0u))
				{
					rcfg.bind_host6 = "::1";
				}
				rcfg.external_port6 = m_cfg.externalPort6;
			}

			if (m_cfg.relayOnly || !hasAnyDirectPeer)
				rcfg.policy = wiiunet::RelayPolicy::kRelayOnly;
			else if (m_cfg.directOnly || !hasRelayEndpoint)
				rcfg.policy = wiiunet::RelayPolicy::kDirectOnly;
			else
				rcfg.policy = wiiunet::RelayPolicy::kAuto;

			std::shared_ptr<wiiunet::RelayClient> relay;
			bool adoptedLive = false;
			if (m_cfg.adoptedRelay)
			{
				auto candidate = std::move(m_cfg.adoptedRelay);
				if (candidate->matches_session(rcfg.match_id, rcfg.local_slot, rcfg.num_players, rcfg.policy))
				{
					relay = std::move(candidate);
					adoptedLive = true;
				}
				else
				{
					candidate->close();
				}
			}

			if (!adoptedLive)
			{
				relay = std::make_shared<wiiunet::RelayClient>();
				if (!relay->open(rcfg, outErr))
				{
					// Fallback to an ephemeral port if the reserved/previous UDP port cannot be rebound immediately.
					if (rcfg.external_port != 0u || rcfg.external_port6 != 0u)
					{
						const uint16_t failedV4Port = rcfg.external_port;
						const std::string failedReason = outErr;
						const bool lostReservedV4Port = (rcfg.external_port != 0u);
						rcfg.external_port = 0u;
						rcfg.external_port6 = 0u;
						if (lostReservedV4Port)
						{
							m_listenPortFellBackToEphemeral = true;
							if (isManualPort)
							{
								std::fprintf(stderr,
									"[4GloryNet] Manual UDP port %u failed to bind (%s); "
									"falling back to automatic ephemeral port\n",
									static_cast<unsigned>(failedV4Port),
									failedReason.c_str());
							}
						}
						if (lostReservedV4Port && !m_cfg.relayOnly && m_effectiveBindHost != "127.0.0.1" &&
						    !wiiunet::nat_traversal_env_disabled())
						{
							rcfg.enable_upnp_natpmp = true;
						}
						outErr.clear();
						if (!relay->open(rcfg, outErr))
						{
							relay->close();
							m_lastError = outErr;
							return false;
						}
					}
					else
					{
						relay->close();
						m_lastError = outErr;
						return false;
					}
				}
				relay->attach_loop_watch(&m_loopWatch);
				if (!relay->start(outErr))
				{
					relay->attach_loop_watch(nullptr);
					relay->close();
					m_lastError = outErr;
					return false;
				}
			}
			else
			{
				relay->attach_loop_watch(&m_loopWatch);
			}

			{
				std::lock_guard rlk(m_relayPtrMtx);
				m_relay = relay;
			}
			m_relayActive.store(true, std::memory_order_release);
			m_qosDowngradedForStall = false;

			const auto bridgePeers = relay->bridge_endpoints();
			if (!m_transport.open("127.0.0.1", 0u, bridgePeers, m_cfg.impairment, outErr))
			{
				relay->attach_loop_watch(nullptr);
				relay->close();
				{
					std::lock_guard rlk(m_relayPtrMtx);
					m_relay.reset();
				}
				m_relayActive.store(false, std::memory_order_release);
				m_lastError = outErr;
				return false;
			}
			relay->set_local_transport_port(m_transport.bound_port());
			if (attemptGen != 0u && IsAttemptCanceled(attemptGen))
			{
				CloseSocketsForReopen(/*sendDisconnectBurst=*/true);
				outErr = "connection canceled";
				m_lastError = outErr;
				return false;
			}
			return true;
		}

		if (!m_transport.open(m_effectiveBindHost, effectiveListenPort, m_cfg.peers, m_cfg.impairment, outErr))
		{
			if (effectiveListenPort != 0u)
			{
				const std::string failedReason = outErr;
				m_listenPortFellBackToEphemeral = true;
				std::fprintf(stderr,
					"[4GloryNet] Manual/pinned UDP port %u failed to bind (%s); "
					"falling back to automatic ephemeral port\n",
					static_cast<unsigned>(effectiveListenPort),
					failedReason.c_str());
				outErr.clear();
				if (!m_transport.open(m_effectiveBindHost, 0u, m_cfg.peers, m_cfg.impairment, outErr))
				{
					m_lastError = outErr;
					return false;
				}
			}
			else
			{
				m_lastError = outErr;
				return false;
			}
		}
		if (attemptGen != 0u && IsAttemptCanceled(attemptGen))
		{
			CloseSocketsForReopen(/*sendDisconnectBurst=*/false);
			outErr = "connection canceled";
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

	bool WiiuNetAdapter::CompleteHandshake(std::string& outErr, bool publishReady)
	{
		if (m_stopRequested.load(std::memory_order_acquire))
		{
			outErr = "rollback handshake canceled";
			m_lastError = outErr;
			return false;
		}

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
		hcfg.stop_requested = &m_stopRequested;

		m_handshake = m_transport.perform_handshake(hcfg);
		if (!m_handshake.ok)
		{
			if (m_handshake.peer_disconnected)
				m_disconnected.store(true, std::memory_order_release);
			outErr = m_handshake.error.empty() ? "libwiiunet handshake failed" : m_handshake.error;
			m_lastError = outErr;
			return false;
		}
		if (m_stopRequested.load(std::memory_order_acquire))
		{
			outErr = "rollback handshake canceled";
			m_lastError = outErr;
			return false;
		}
		// P0-3: Verify post-S4CP / post-S4SS / DesyncReplay ComputeMatchSetupKey barrier
		// carried in local_app_blob before Frame 0 so mismatched stage/form/setup aborts cleanly!
		int skMismatchSlot = -1;
		if (auto skErr = VerifyHandshakeSetupKeyBlobs(
		        m_cfg.localSlot, m_cfg.numPlayers, m_cfg.localAppBlob, m_handshake.peer_app_blobs, &skMismatchSlot))
		{
			m_handshake.ok = false;
			m_handshake.config_mismatch = true;
			m_handshake.mismatch_slot = skMismatchSlot;
			m_handshake.error = *skErr;
			outErr = *skErr;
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

		const uint64_t nowUs = NowUs();
		{
			std::lock_guard ioLk(m_ioMtx);
			m_session.reset(scfg);
			ResetLastWiiuNetDesyncDiagnostics();
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s != m_cfg.localSlot)
					m_session.set_peer_capabilities(s, m_handshake.peer_caps[static_cast<size_t>(s)]);
			}

			m_lastSentLocal = wiiunet::InputBlob{};
			m_lastEarlyPayload = wiiunet::InputBlob{};
			const EarlySuggestRuleMode earlyRuleMode = m_cfg.earlyRuleMode.value_or(
				ResolveLiveEarlySuggestRuleMode(m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad));
			m_earlyFilter.Configure(InputSizeBytes(), LocalEarlyClassifier(), earlyRuleMode);
			m_earlyFilter.ResetFrame(-1, m_lastSentLocal.data.data());
			m_earlyDamper.configure(InputSizeBytes(), LocalEarlyClassifier());
			m_earlyDamper.reset();
			m_earlySeq = 0u;
			m_hasLastEarly = false;
			m_lastEarlyTargetFrame = -1;
			m_lastConfirmedDamperFrame = -1;
			m_lastLocalRawMappedVpad = 0u;
			m_prevFrameRolledBack = false;
			m_framesSimulated = 0u;
			m_frame0BarrierPending = false;
			m_inFrame0Barrier = false;
			m_frame0BarrierCompleted = false;
			m_frame0LiveInputSubmitted = false;
			m_frame0BarrierDoneUs = 0u;
			m_lastFrame0BarrierWaitUs = 0u;
			m_lastPollNetworkUs = 0u;
			m_stalePingPongDropped = 0u;
			m_preFrame0InputSuppressed = 0u;
			m_peerFrame0Ready.fill(false);
			m_preMatchSeededMaxFrame.fill(-1);
			m_peerLastTransportRxUs.fill(0u);
			m_stallStartUs.store(0u, std::memory_order_release);
			m_stallWaits = 0u;
			m_suggestionsSent = 0u;
			m_asyncEarlyInputsSent.store(0u, std::memory_order_release);
			m_deferredRxHead = 0u;
			m_deferredRxCount = 0u;
			m_deferredEarlyPeeks = 0u;
			m_holdRxActive = false;
			m_effectiveLocalDelay.store(scfg.local_delay, std::memory_order_release);
			m_prepaidRollbackPending.store(false, std::memory_order_release);
			m_prepaidResimActive = false;
			m_pendingLiveDueUs = 0u;
			m_pendingLivePeriodUs = m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683ull;
			m_pendingLivePaceDeltaUs = 0;
			m_prepaidResimStartUs = 0u;
			m_prepaidResimFrames = 0u;
			m_prepaidFlushesThisFrame = 0u;
			m_deferredLocal.Clear();
			m_lastLiveSubmitUs = 0u;
			m_lastLiveFrameBoundaryUs = 0u;
			m_perf.Reset();
			Rollback::ResetLivePresentTelemetry();
			m_emaResimUs = 1500.0;
			m_nextFrameWallUs = nowUs;
			m_lastLiveFrameStartUs = nowUs;
			m_lastPaceThrottleSlackUs = 0u;
			m_overrunRecoveryDebtUs = 0u;
			m_nonPrepaidLiveStartUs = 0u;
			m_expectingNonPrepaidLiveStart = false;
			m_prevFrameNominalPeriodUs = m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683ull;
			m_prevFrameHadSchedule = false;
			m_prevFrameRollbackOrStall = false;
			m_liveFrameInheritedOverrun = false;
			m_cachedWireMode.store(static_cast<uint8_t>(m_cfg.mode), std::memory_order_release);
			m_cachedGcMode.store(m_cfg.gcMode, std::memory_order_release);
			m_cachedLocalPadType.store(SlotPadType(m_cfg.localSlot), std::memory_order_release);
			m_cachedPeriodUs.store(m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683u, std::memory_order_release);
			m_earlyHookArmed.store(false, std::memory_order_release);
			m_audioSlowPaceGate.Reset();
			SyncCachedSessionFramesLocked();
		}
		Rollback::SetCurrentFrameDueNs(0LL);
		m_pacingTimer.ResetCancel();
		m_loopWatch.arm(nowUs);
		m_loopWatch.set_phase("handshake_done");
		g_activeSlowPaceRate.store(1.0, std::memory_order_release);
		ResetLoopWatchLatch(nowUs, m_loopWatch.stall_report_count());
		m_connected.store(true, std::memory_order_release);
		m_disconnected.store(false, std::memory_order_release);
		m_postMatchFastDetachTimedOut.store(false, std::memory_order_release);
		if (publishReady)
			m_sessionReady.store(true, std::memory_order_release);
		else
			m_sessionReady.store(false, std::memory_order_release);
		return true;
	}

	bool WiiuNetAdapter::Start(const WiiuNetConfig& cfg, std::string& outErr, bool publishReady, uint64_t attemptGen)
	{
		if (!OpenSocket(cfg, outErr, attemptGen))
			return false;
		if (!CompleteHandshake(outErr, publishReady))
		{
			CloseSocketsForReopen(/*sendDisconnectBurst=*/false);
			return false;
		}
		return true;
	}

	std::shared_ptr<wiiunet::RelayClient> WiiuNetAdapter::SnapshotRelay() const noexcept
	{
		std::lock_guard rlk(m_relayPtrMtx);
		return m_relay;
	}

	uint16_t WiiuNetAdapter::ExternalBoundPort() const noexcept
	{
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
				return r->external_bound_port();
		}
		return m_transport.bound_port();
	}

	uint16_t WiiuNetAdapter::ExternalBoundPort6() const noexcept
	{
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
				return r->external_bound_port6();
		}
		return 0u;
	}

	bool WiiuNetAdapter::RelayRegistered() const noexcept
	{
		if (!m_relayActive.load(std::memory_order_acquire))
			return false;
		auto r = SnapshotRelay();
		return r && r->relay_registered();
	}

	wiiunet::RelayRouteKind WiiuNetAdapter::PeerRoute(int remoteSlot) const noexcept
	{
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
				return r->peer_route(remoteSlot);
		}
		if (m_connected.load(std::memory_order_acquire))
			return wiiunet::RelayRouteKind::kDirectP2P;
		return wiiunet::RelayRouteKind::kUnconnected;
	}

	bool WiiuNetAdapter::PeerUsingIpv6(int remoteSlot) const noexcept
	{
		if (!m_relayActive.load(std::memory_order_acquire))
			return false;
		auto r = SnapshotRelay();
		return r && r->peer_using_ipv6(remoteSlot);
	}

	uint16_t WiiuNetAdapter::PeerDirectRttMs(int remoteSlot) const noexcept
	{
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
				return r->peer_direct_rtt_ms(remoteSlot);
		}
		return 0xFFFFu;
	}

	uint16_t WiiuNetAdapter::PeerRelayedRttMs(int remoteSlot) const noexcept
	{
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
				return r->peer_relayed_rtt_ms(remoteSlot);
		}
		return 0xFFFFu;
	}

	uint16_t WiiuNetAdapter::ActiveRelayRttMs() const noexcept
	{
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
				return r->active_relay_rtt_ms();
		}
		return 0xFFFFu;
	}

	wiiunet::NatMappingStatus WiiuNetAdapter::RelayNatMappingStatus() const noexcept
	{
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
				return r->nat_mapping_status();
		}
		return wiiunet::NatMappingStatus{};
	}

	wiiunet::RelayStats WiiuNetAdapter::RelayStats() const noexcept
	{
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
				return r->stats();
		}
		return wiiunet::RelayStats{};
	}

	void WiiuNetAdapter::DowngradeQos() noexcept
	{
		if (auto r = SnapshotRelay())
			r->downgrade_qos();
	}

	bool WiiuNetAdapter::QosIsActive() const noexcept
	{
		if (!m_relayActive.load(std::memory_order_acquire))
			return false;
		auto r = SnapshotRelay();
		return r && r->qos_is_active();
	}

	uint32_t WiiuNetAdapter::QosTrackedDestCount() const noexcept
	{
		if (!m_relayActive.load(std::memory_order_acquire))
			return 0u;
		auto r = SnapshotRelay();
		return r ? r->qos_tracked_dest_count() : 0u;
	}

	size_t WiiuNetAdapter::FlushMatchEndInputTail(uint32_t tailFrames) noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		if (!m_connected.load(std::memory_order_acquire) || !m_transport.is_open() || tailFrames == 0u)
			return 0u;
		const uint32_t count = std::min<uint32_t>(tailFrames, 16u);
		const uint64_t nowUs = NowUs();
		size_t flushed = 0u;
		for (uint32_t i = 0u; i < count; ++i)
		{
			m_session.submit_local_input(m_lastSentLocal, nowUs);
			FlushOutboxLocked(nowUs);
			++flushed;
		}
		// One final redundant outbox flush so all 2P/3P/4P remote peers receive the complete
		// tail window before our socket sends kDisconnect and closes.
		FlushOutboxLocked(nowUs);
		return flushed;
	}

	size_t WiiuNetAdapter::SendDisconnectBurstLocked(uint32_t burstCount) noexcept
	{
		if (burstCount == 0u)
			return 0u;
		const uint32_t count = std::min<uint32_t>(burstCount, 8u);
		const uint64_t nowUs = NowUs();
		size_t sentTotal = 0u;
		std::array<uint8_t, wiiunet::kMaxDatagramBytes> buf{};
		auto relay = SnapshotRelay();
		if (m_transport.is_open())
		{
			for (uint32_t burst = 0u; burst < count; ++burst)
			{
				wiiunet::WirePacket disc{};
				disc.type = wiiunet::PacketType::kDisconnect;
				disc.session_id = m_cfg.sessionId;
				disc.sender_slot = static_cast<uint8_t>(m_cfg.localSlot);
				disc.seq = static_cast<uint16_t>(burst);
				disc.ack_frame = m_session.confirmed_frame();
				size_t len = 0u;
				if (!wiiunet::encode_wire_packet(disc, buf, len, InputSizeBytes()))
					break;
				const int numP = std::clamp(m_cfg.numPlayers, 0, wiiunet::kMaxPlayers);
				for (int slot = 0; slot < numP; ++slot)
				{
					if (slot == m_cfg.localSlot)
						continue;
					if (m_transport.send_to_slot(slot, buf.data(), len, nowUs, /*bypass_impairment=*/true))
						++sentTotal;
				}
			}
			m_transport.flush_outgoing(nowUs);
			if (relay && relay->is_open())
			{
				relay->poll_once(nowUs);
				relay->poll_once(nowUs + 1000ull);
			}
			return sentTotal;
		}
		// Pre-match cancel before RollbackTransport::open() completed: transmit kDisconnect
		// directly through the open/adopted RelayClient so the opponent aborts immediately (#831).
		if (relay && relay->is_open())
		{
			wiiunet::WirePacket disc{};
			disc.type = wiiunet::PacketType::kDisconnect;
			disc.session_id = (m_cfg.sessionId != 0u) ? m_cfg.sessionId : 1u;
			disc.sender_slot = static_cast<uint8_t>(std::clamp(m_cfg.localSlot, 0, wiiunet::kMaxPlayers - 1));
			disc.seq = 0u;
			disc.ack_frame = -1;
			size_t len = 0u;
			if (wiiunet::encode_wire_packet(disc, buf, len, InputSizeBytes()) && len > 0u)
			{
				sentTotal = relay->send_raw_payload_to_all_peers(buf.data(), len, count);
			}
		}
		return sentTotal;
	}

	size_t WiiuNetAdapter::SendDisconnectBurst(uint32_t burstCount) noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		return SendDisconnectBurstLocked(burstCount);
	}

	void WiiuNetAdapter::SyncCachedSessionFramesLocked() noexcept
	{
		m_cachedCurrentFrame.store(m_session.current_frame(), std::memory_order_release);
		m_cachedSessionFramePair.store(
			PackSessionFramePair(m_session.confirmed_frame(), m_session.pending_rollback_target_frame()),
			std::memory_order_release);
	}

	wiiunet::SessionStats WiiuNetAdapter::SessionStats() const noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		return m_session.stats();
	}

	wiiunet::TransportStats WiiuNetAdapter::TransportStats() const noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		return m_transport.stats();
	}

	void WiiuNetAdapter::CloseSocketsForReopen(bool sendDisconnectBurst) noexcept
	{
		g_activeSlowPaceRate.store(1.0, std::memory_order_release);
		m_earlyHookArmed.store(false, std::memory_order_release);
		m_pacingTimer.Cancel();
		ClearCachedBarrierAck();
		m_loopWatch.disarm();
		m_stallStartUs.store(0u, std::memory_order_release);
		Rollback::SetCurrentFrameDueNs(0LL);
		ResetLoopWatchLatch(0u, m_loopWatch.stall_report_count());
		m_postMatchStallTimeoutUs.store(0u, std::memory_order_release);
		m_sessionReady.store(false, std::memory_order_release);
		{
			std::lock_guard ioLk(m_ioMtx);
			m_audioSlowPaceGate.Reset();
			if (m_connected.exchange(false, std::memory_order_acq_rel) && m_transport.is_open() && sendDisconnectBurst)
			{
				// Send a 3-datagram kDisconnect burst so single-packet UDP loss never triggers a 7s stall.
				(void)SendDisconnectBurstLocked(kDisconnectBurstCount);
			}
			m_transport.close();
			m_deferredRxHead = 0u;
			m_deferredRxCount = 0u;
			m_holdRxActive = false;
			m_prepaidRollbackPending.store(false, std::memory_order_release);
			m_prepaidResimActive = false;
			m_pendingLiveDueUs = 0u;
			m_pendingLivePeriodUs = 16683ull;
			m_pendingLivePaceDeltaUs = 0;
			m_prepaidResimStartUs = 0u;
			m_prepaidResimFrames = 0u;
			m_prepaidFlushesThisFrame = 0u;
			m_overrunRecoveryDebtUs = 0u;
			m_nonPrepaidLiveStartUs = 0u;
			m_expectingNonPrepaidLiveStart = false;
			m_deferredLocal.Clear();
			m_lastLiveSubmitUs = 0u;
			m_lastLiveFrameBoundaryUs = 0u;
			m_framesSimulated = 0u;
			m_frame0BarrierPending = false;
			m_inFrame0Barrier = false;
			m_frame0BarrierCompleted = false;
			m_frame0LiveInputSubmitted = false;
			m_frame0BarrierDoneUs = 0u;
			m_lastFrame0BarrierWaitUs = 0u;
			m_lastPollNetworkUs = 0u;
			m_peerFrame0Ready.fill(false);
			m_preMatchSeededMaxFrame.fill(-1);
			m_peerLastTransportRxUs.fill(0u);
			m_stallWaits = 0u;
			m_cachedCurrentFrame.store(0, std::memory_order_release);
			m_cachedSessionFramePair.store(PackSessionFramePair(-1, -1), std::memory_order_release);
		}
		std::shared_ptr<wiiunet::RelayClient> relayToClose;
		{
			std::lock_guard rlk(m_relayPtrMtx);
			relayToClose = std::move(m_relay);
		}
		m_cfg.adoptedRelay.reset();
		const bool wasRelayActive = m_relayActive.exchange(false, std::memory_order_acq_rel);
		if (relayToClose)
		{
			if ((sendDisconnectBurst || wasRelayActive) && relayToClose->is_open())
			{
				// Synchronously drain queued bridge datagrams (match-end input tail,
				// kSetupActionLrasAbort, kSetupActionDesyncAbort, or kDisconnect burst)
				// onto the real WAN UDP socket before RelayClient::close() stops the
				// worker thread and closes bridge_sock.
				const uint64_t flushUs = NowUs();
				relayToClose->poll_once(flushUs);
				relayToClose->poll_once(flushUs + 1000ull);
			}
			relayToClose->attach_loop_watch(nullptr);
			if (wasRelayActive || relayToClose->is_open())
				relayToClose->close();
		}
		m_qosDowngradedForStall = false;
	}

	void WiiuNetAdapter::Shutdown(bool sendDisconnectBurst)
	{
		m_stopRequested.store(true, std::memory_order_release);
		CloseSocketsForReopen(sendDisconnectBurst);
	}

	size_t WiiuNetAdapter::DrainDeferredRxLocked() noexcept
	{
		size_t drained = 0u;
		while (m_deferredRxCount > 0u)
		{
			const auto& entry = m_deferredRx[m_deferredRxHead];
			m_session.on_packet_received(
				std::span<const uint8_t>(entry.data.data(), entry.len),
				entry.arrivalUs,
				entry.fromSlot);
			m_deferredRxHead = (m_deferredRxHead + 1u) % kMaxDeferredRxPackets;
			--m_deferredRxCount;
			++drained;
		}
		return drained;
	}

	void WiiuNetAdapter::EnqueueDeferredRxLocked(uint64_t arrivalUs, int fromSlot, const uint8_t* data, size_t len) noexcept
	{
		if (!data || len == 0u || len > wiiunet::kMaxDatagramBytes)
			return;
		if (m_deferredRxCount >= kMaxDeferredRxPackets)
		{
			// Bounded ring: flush the oldest deferred packet rather than dropping or allocating.
			const auto& oldest = m_deferredRx[m_deferredRxHead];
			m_session.on_packet_received(
				std::span<const uint8_t>(oldest.data.data(), oldest.len),
				oldest.arrivalUs,
				oldest.fromSlot);
			m_deferredRxHead = (m_deferredRxHead + 1u) % kMaxDeferredRxPackets;
			--m_deferredRxCount;
		}
		const size_t tail = (m_deferredRxHead + m_deferredRxCount) % kMaxDeferredRxPackets;
		auto& slot = m_deferredRx[tail];
		slot.arrivalUs = arrivalUs;
		slot.fromSlot = fromSlot;
		slot.len = len;
		std::memcpy(slot.data.data(), data, len);
		++m_deferredRxCount;
		m_perf.NoteHoldRxDefer();
	}

	uint64_t WiiuNetAdapter::CurrentStallMsAt(uint64_t nowUs) const noexcept
	{
		const uint64_t startUs = m_stallStartUs.load(std::memory_order_acquire);
		if (startUs == 0u || nowUs <= startUs)
			return 0u;
		return (nowUs - startUs) / 1000ull;
	}

	void WiiuNetAdapter::ResetLoopWatchLatch(uint64_t nowUs, uint64_t baselineCount) noexcept
	{
		m_lastLoopWatchBeatUs.store(nowUs, std::memory_order_release);
		m_lastCompletedStallMs.store(0u, std::memory_order_release);
		m_lastLoggedStallReports.store(baselineCount, std::memory_order_release);
		std::lock_guard lk(m_loopWatchPollMtx);
		m_loopWatchLatch.Reset(baselineCount);
	}

	void WiiuNetAdapter::LatchLoopWatchStallState(uint64_t nowUs) noexcept
	{
		if (!m_loopWatch.is_armed())
			return;
		const wiiunet::StallCause liveCause = m_loopWatch.last_cause();
		if (liveCause == wiiunet::StallCause::kNone)
			return;
		const uint64_t count = m_loopWatch.stall_report_count();
		uint64_t durMs = CurrentStallMsAt(nowUs);
		if (durMs == 0u)
		{
			const uint64_t lastBeatUs = m_lastLoopWatchBeatUs.load(std::memory_order_acquire);
			if (lastBeatUs != 0u && nowUs > lastBeatUs)
				durMs = (nowUs - lastBeatUs) / 1000ull;
		}
		if (durMs == 0u)
			durMs = m_lastCompletedStallMs.load(std::memory_order_acquire);
		std::lock_guard lk(m_loopWatchPollMtx);
		m_loopWatchLatch.ObserveLive(count, liveCause, durMs, m_cachedCurrentFrame.load(std::memory_order_acquire));
	}

	void WiiuNetAdapter::ClearStallStart(uint64_t nowUs) noexcept
	{
		const uint64_t startUs = m_stallStartUs.load(std::memory_order_acquire);
		if (startUs == 0u)
			return;
		const uint64_t durMs = (nowUs > startUs) ? ((nowUs - startUs) / 1000ull) : 0u;
		if (durMs > 0u)
		{
			m_lastCompletedStallMs.store(durMs, std::memory_order_release);
			std::lock_guard ioLk(m_ioMtx);
			m_perf.NoteStallMs(durMs);
		}
		LatchLoopWatchStallState(nowUs);
		m_stallStartUs.store(0u, std::memory_order_release);
	}

	void WiiuNetAdapter::RecordLoopWatchBeat(uint64_t nowUs,
	                                         uint32_t frame,
	                                         uint32_t resimCount,
	                                         const char* phaseLiteral) noexcept
	{
		const uint64_t prevBeatUs = m_lastLoopWatchBeatUs.load(std::memory_order_acquire);
		if (prevBeatUs != 0u && nowUs > prevBeatUs && (nowUs - prevBeatUs) >= 500'000ull)
		{
			const uint64_t beatGapMs = (nowUs - prevBeatUs) / 1000ull;
			if (beatGapMs > m_lastCompletedStallMs.load(std::memory_order_acquire))
				m_lastCompletedStallMs.store(beatGapMs, std::memory_order_release);
		}
		// Latch any active non-recovery LoopWatch report BEFORE beat() allows RelayClient's
		// background poll_watchdog() to detect recovery and clear last_cause_ back to kNone.
		LatchLoopWatchStallState(nowUs);
		m_lastLoopWatchBeatUs.store(nowUs, std::memory_order_release);
		m_loopWatch.beat(nowUs, frame, resimCount, phaseLiteral);
	}

	bool WiiuNetAdapter::PollLoopWatchdog(uint64_t nowUs, wiiunet::LoopStallReport* outReport) noexcept
	{
		std::lock_guard lk(m_loopWatchPollMtx);
		wiiunet::LoopStallReport localRep{};
		const bool fired = m_loopWatch.poll_watchdog(nowUs, &localRep);
		if (fired)
		{
			if (!localRep.recovered)
				m_loopWatchLatch.ObserveReport(m_loopWatch.stall_report_count(), localRep);
			if (outReport != nullptr)
				*outReport = localRep;
		}
		return fired;
	}

	void WiiuNetAdapter::DisarmLoopWatch() noexcept
	{
		m_loopWatch.disarm();
		ResetLoopWatchLatch(0u, m_loopWatch.stall_report_count());
	}

	bool WiiuNetAdapter::ConsumeLoopWatchStallLog(uint64_t nowUs, std::string& outLine) noexcept
	{
		outLine.clear();
		if (!m_loopWatch.is_armed())
			return false;
		if (!m_relayActive.load(std::memory_order_acquire))
		{
			wiiunet::LoopStallReport rep{};
			if (PollLoopWatchdog(nowUs, &rep))
			{
				const uint64_t count = m_loopWatch.stall_report_count();
				m_lastLoggedStallReports.store(count, std::memory_order_release);
				{
					std::lock_guard lk(m_loopWatchPollMtx);
					m_loopWatchLatch.MarkLogged(count);
				}
				char line[256]{};
				const size_t n = wiiunet::LoopWatch::format_report(rep, line, sizeof(line));
				if (n > 0u)
				{
					outLine.assign(line, n);
					return true;
				}
			}
			return false;
		}
		// When RelayClient is active, RelayClient's background thread owns poll_watchdog().
		// Use the latched non-recovery stall cause and duration so a recovery before
		// ConsumeLoopWatchStallLog() never prints misleading cause=none stallMs=0 (#297).
		const uint64_t count = m_loopWatch.stall_report_count();
		const wiiunet::StallCause liveCause = m_loopWatch.last_cause();
		uint64_t liveDurMs = CurrentStallMsAt(nowUs);
		if (liveDurMs == 0u && liveCause != wiiunet::StallCause::kNone)
		{
			const uint64_t lastBeatUs = m_lastLoopWatchBeatUs.load(std::memory_order_acquire);
			// Ignore fresh post-recovery beats (< 500 ms) so a recovery beat before RelayClient's
			// 100 ms watchdog clears last_cause_ never overwrites the real stall duration with ~1 ms (#420).
			if (lastBeatUs != 0u && nowUs > lastBeatUs && (nowUs - lastBeatUs) >= 500'000ull)
				liveDurMs = (nowUs - lastBeatUs) / 1000ull;
		}
		const uint64_t fallbackMs = m_lastCompletedStallMs.load(std::memory_order_acquire);
		const int32_t liveFrame = m_cachedCurrentFrame.load(std::memory_order_acquire);
		bool emitted = false;
		{
			std::lock_guard lk(m_loopWatchPollMtx);
			emitted = m_loopWatchLatch.ConsumeRelayStallLog(
				count, liveCause, liveDurMs, liveFrame, fallbackMs, outLine);
		}
		if (emitted)
			m_lastLoggedStallReports.store(count, std::memory_order_release);
		return emitted;
	}

	void WiiuNetAdapter::SendFrame0ReadySignalLocked(uint64_t nowUs) noexcept
	{
		const uint8_t payload[1] = { static_cast<uint8_t>(std::clamp(m_cfg.localDelay, 0, 255)) };
		(void)SendGameSetupActionLocked(
			kSetupActionFrame0Ready,
			0xFFu,
			std::span<const uint8_t>(payload, 1u),
			m_matchIndex,
			nowUs);
	}

	bool WiiuNetAdapter::AllRemotePeersFrame0ReadyLocked() const noexcept
	{
		if (!m_session.all_remote_peers_confirmed_frame(0))
			return false;
		const auto st = m_session.stats();
		const int n = std::clamp(m_cfg.numPlayers, 2, wiiunet::kMaxPlayers);
		for (int s = 0; s < n; ++s)
		{
			if (s == m_cfg.localSlot)
				continue;
			const auto& peer = st.peers[static_cast<size_t>(s)];
			if (!peer.connected || peer.disconnected)
				continue;
			if (m_peerFrame0Ready[static_cast<size_t>(s)])
				continue;
			// Backward-compatible check for older peers (e.g. 0.3.18) that leaked
			// pre-seeded neutral delay frames [0..peerDelay-1] during ConnectPreMatch:
			// require at least one frame strictly beyond the leaked pre-match frame.
			if (peer.last_confirmed_frame <= m_preMatchSeededMaxFrame[static_cast<size_t>(s)])
				return false;
		}
		return true;
	}

	bool WiiuNetAdapter::ShouldDropInboundPingPong(const wiiunet::WirePacket& wp,
	                                               uint64_t /*nowUs*/,
	                                               bool postLocalStallDrain) const noexcept
	{
		if (wp.type == wiiunet::PacketType::kPing)
		{
			// Drop locally-queued kPing packets drained right after a >=120 ms local
			// stall (BattleScene load, BaseSnapshot restore, RollbackCow::Init, shader
			// sync compile) so we never echo a stale timestamp and poison our peer's RTT.
			return postLocalStallDrain;
		}
		if (wp.type == wiiunet::PacketType::kPong)
		{
			// Drop locally-stalled pongs, pongs arriving while waiting in frame0_barrier
			// on a loading peer, and stale pongs echoed from pings sent before frame0_barrier
			// completed (eliminating artificial 500-1500 ms match-start ping/jitter spikes).
			if (postLocalStallDrain || m_inFrame0Barrier)
				return true;
			if (m_frame0BarrierDoneUs != 0u && wp.timestamp_us < m_frame0BarrierDoneUs)
				return true;
		}
		return false;
	}

	void WiiuNetAdapter::DeliverFilteredInboundDatagramLocked(const uint8_t* data,
	                                                          size_t len,
	                                                          uint64_t nowUs,
	                                                          int fromSlot,
	                                                          bool postLocalStallDrain) noexcept
	{
		if (!data || len == 0u)
			return;
		if (len >= wiiunet::kWireHeaderBytes + wiiunet::kWireCrcBytes)
		{
			const auto pktType = static_cast<wiiunet::PacketType>(data[5]);
			if (pktType == wiiunet::PacketType::kPing)
			{
				if (postLocalStallDrain)
				{
					++m_stalePingPongDropped;
					return;
				}
			}
			else if (pktType == wiiunet::PacketType::kPong)
			{
				if (postLocalStallDrain || m_inFrame0Barrier)
				{
					++m_stalePingPongDropped;
					return;
				}
				if (m_frame0BarrierDoneUs != 0u)
				{
					wiiunet::WirePacket wp{};
					if (wiiunet::decode_wire_packet(std::span<const uint8_t>(data, len), wp, InputSizeBytes(), ActiveClassifier()) &&
					    ShouldDropInboundPingPong(wp, nowUs, postLocalStallDrain))
					{
						++m_stalePingPongDropped;
						return;
					}
				}
			}
			else if (pktType == wiiunet::PacketType::kBundle &&
			         (postLocalStallDrain || m_inFrame0Barrier ||
			          (m_frame0BarrierDoneUs != 0u && nowUs < m_frame0BarrierDoneUs + 3'000'000ull)))
			{
				std::array<wiiunet::WirePacket, wiiunet::kMaxBundledMessages> subPkts{};
				size_t subCount = 0u;
				if (wiiunet::decode_wire_bundle(std::span<const uint8_t>(data, len), subPkts, subCount, InputSizeBytes(), ActiveClassifier()) &&
				    subCount > 0u)
				{
					bool droppedAny = false;
					for (size_t i = 0u; i < subCount; ++i)
					{
						if (ShouldDropInboundPingPong(subPkts[i], nowUs, postLocalStallDrain))
						{
							++m_stalePingPongDropped;
							droppedAny = true;
						}
					}
					if (!droppedAny)
					{
						m_session.on_packet_received(std::span<const uint8_t>(data, len), nowUs, fromSlot);
						return;
					}
					std::array<uint8_t, wiiunet::kMaxDatagramBytes> subBuf{};
					for (size_t i = 0u; i < subCount; ++i)
					{
						if (ShouldDropInboundPingPong(subPkts[i], nowUs, postLocalStallDrain))
							continue;
						size_t subLen = 0u;
						if (wiiunet::encode_wire_packet(subPkts[i], subBuf, subLen, InputSizeBytes()))
							m_session.on_packet_received(std::span<const uint8_t>(subBuf.data(), subLen), nowUs, fromSlot);
					}
					return;
				}
			}
		}
		m_session.on_packet_received(std::span<const uint8_t>(data, len), nowUs, fromSlot);
	}

	void WiiuNetAdapter::FlushOutboxLocked(uint64_t nowUs) noexcept
	{
		struct FlushCtx
		{
			WiiuNetAdapter* self;
			uint64_t nowUs;
		} ctx{this, nowUs};
		m_session.drain_outgoing_cb(&ctx, [](void* raw, int targetSlot, const uint8_t* data, size_t len) {
			auto* c = static_cast<FlushCtx*>(raw);
			auto* self = c->self;
			const bool filterInputs = !self->m_frame0LiveInputSubmitted;
			const bool filterPings = self->m_inFrame0Barrier;
			if ((filterInputs || filterPings) && data && len >= wiiunet::kWireHeaderBytes + wiiunet::kWireCrcBytes)
			{
				const auto type = static_cast<wiiunet::PacketType>(data[5]);
				if (filterInputs && (type == wiiunet::PacketType::kInput || type == wiiunet::PacketType::kEarlyInput))
				{
					++self->m_preFrame0InputSuppressed;
					return;
				}
				if (filterPings && type == wiiunet::PacketType::kPing)
				{
					++self->m_stalePingPongDropped;
					return;
				}
				if (type == wiiunet::PacketType::kBundle)
				{
					std::array<wiiunet::WirePacket, wiiunet::kMaxBundledMessages> subPkts{};
					size_t subCount = 0u;
					if (wiiunet::decode_wire_bundle(std::span<const uint8_t>(data, len), subPkts, subCount, self->InputSizeBytes(), self->ActiveClassifier()) &&
					    subCount > 0u)
					{
						std::array<uint8_t, wiiunet::kMaxDatagramBytes> subBuf{};
						for (size_t i = 0u; i < subCount; ++i)
						{
							const auto st = subPkts[i].type;
							if (filterInputs && (st == wiiunet::PacketType::kInput || st == wiiunet::PacketType::kEarlyInput))
							{
								++self->m_preFrame0InputSuppressed;
								continue;
							}
							if (filterPings && st == wiiunet::PacketType::kPing)
							{
								++self->m_stalePingPongDropped;
								continue;
							}
							size_t subLen = 0u;
							if (wiiunet::encode_wire_packet(subPkts[i], subBuf, subLen, self->InputSizeBytes()))
								self->m_transport.send_to_slot(targetSlot, subBuf.data(), subLen, c->nowUs);
						}
						return;
					}
				}
			}
			self->m_transport.send_to_slot(targetSlot, data, len, c->nowUs);
		});
		m_transport.flush_outgoing(nowUs);
	}

	void WiiuNetAdapter::UpdateDisconnectedFlagLocked() noexcept
	{
		if (m_session.any_peer_disconnected())
		{
			m_postMatchFastDetachTimedOut.store(false, std::memory_order_release);
			m_disconnected.store(true, std::memory_order_release);
		}
	}

	size_t WiiuNetAdapter::PollNetworkLocked(uint64_t nowUs, bool holdRx, bool& outNeedLatchStall) noexcept
	{
		outNeedLatchStall = false;
		if (!m_transport.is_open())
			return 0u;

		if (!holdRx && m_deferredRxCount > 0u)
			(void)DrainDeferredRxLocked();

		const bool postLocalStallDrain =
			(m_lastPollNetworkUs != 0u && nowUs > m_lastPollNetworkUs &&
			 (nowUs - m_lastPollNetworkUs) >= kLocalStallPingDrainThresholdUs);

		struct RecvCtx
		{
			WiiuNetAdapter* self;
			uint64_t nowUs;
			bool holdRx;
			bool postLocalStallDrain;
		} rctx{this, nowUs, holdRx, postLocalStallDrain};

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

			// Ignore setup control packets that are not rollback gameplay inputs/acks,
			// while recording verified per-peer transport liveness for the Frame-0 barrier.
			if (len >= wiiunet::kWireHeaderBytes + wiiunet::kWireCrcBytes &&
			    (data[5] == static_cast<uint8_t>(wiiunet::PacketType::kMatchSetupChunk) ||
			     data[5] == static_cast<uint8_t>(wiiunet::PacketType::kSetupBarrier) ||
			     data[5] == static_cast<uint8_t>(wiiunet::PacketType::kSetupBarrierAck) ||
			     data[5] == static_cast<uint8_t>(wiiunet::PacketType::kSetupHeartbeat)))
			{
				wiiunet::WirePacket sp{};
				if (fromSlot >= 0 && fromSlot < self->m_cfg.numPlayers &&
				    fromSlot != self->m_cfg.localSlot &&
				    wiiunet::decode_wire_packet(std::span<const uint8_t>(data, len), sp, self->InputSizeBytes(), self->ActiveClassifier()) &&
				    sp.session_id == self->m_cfg.sessionId &&
				    sp.sender_slot == static_cast<uint8_t>(fromSlot))
				{
					self->m_peerLastTransportRxUs[static_cast<size_t>(fromSlot)] = c->nowUs;
				}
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
					if (sessionOk && slotOk)
					{
						self->m_peerLastTransportRxUs[static_cast<size_t>(fromSlot)] = c->nowUs;
						if (wp.setup_action_kind == kSetupActionDesyncAbort)
						{
							if (ShouldAcceptRemoteDesyncActionForMatch(wp.setup_match_index, self->m_matchIndex))
							{
								DesyncAbortNotice notice{};
								if (DecodeDesyncAbortWire(wp.setup_payload.data(), wp.setup_payload_len, notice))
									RecordRemoteDesyncAbort(fromSlot, notice.frame);
							}
							return;
						}
						if (wp.setup_action_kind == kSetupActionLrasAbort)
						{
							if (ShouldAcceptRemoteDesyncActionForMatch(wp.setup_match_index, self->m_matchIndex))
							{
								LrasAbortNotice notice{};
								if (DecodeLrasAbortWire(wp.setup_payload.data(), wp.setup_payload_len, notice))
									RecordRemoteLrasAbort(fromSlot, notice.frame);
							}
							return;
						}
						if (wp.setup_action_kind == kSetupActionDesyncDigestV2)
						{
							if (ShouldAcceptRemoteDesyncActionForMatch(wp.setup_match_index, self->m_matchIndex))
							{
								DesyncDigestV2Summary rem{};
								if (DecodeDesyncDigestV2Wire(wp.setup_payload.data(), wp.setup_payload_len, rem))
								{
									RecordRemoteDesyncDigest(fromSlot, rem);
									// Backward-compatible mutual desync latch for peers that only send DesyncDigestV2.
									RecordRemoteDesyncAbort(fromSlot, rem.frame);
								}
							}
							return;
						}
						if (wp.setup_action_kind == kSetupActionFrame0Ready)
						{
							if (fromSlot >= 0 && fromSlot < wiiunet::kMaxPlayers &&
							    wp.setup_match_index == self->m_matchIndex)
							{
								self->m_peerFrame0Ready[static_cast<size_t>(fromSlot)] = true;
							}
							return;
						}
						if (self->m_rxSetupActions.size() < 64u)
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
					}
					return;
				}
			}
			if (c->holdRx && PacketDeferrableUnderHoldRx(data, len))
			{
				if (IsPiggybackedEarlyInputDatagram(data, len))
				{
					self->m_session.peek_deferred_early_suggestion(std::span<const uint8_t>(data, len), fromSlot);
					++self->m_deferredEarlyPeeks;
				}
				self->EnqueueDeferredRxLocked(c->nowUs, fromSlot, data, len);
				return;
			}
			if (fromSlot >= 0 && fromSlot < self->m_cfg.numPlayers &&
			    fromSlot != self->m_cfg.localSlot &&
			    len >= wiiunet::kWireHeaderBytes + wiiunet::kWireCrcBytes &&
			    data[5] != static_cast<uint8_t>(wiiunet::PacketType::kDisconnect))
			{
				wiiunet::WirePacket lp{};
				if (wiiunet::decode_wire_packet(std::span<const uint8_t>(data, len), lp, self->InputSizeBytes(), self->ActiveClassifier()) &&
				    lp.session_id == self->m_cfg.sessionId &&
				    lp.sender_slot == static_cast<uint8_t>(fromSlot))
				{
					self->m_peerLastTransportRxUs[static_cast<size_t>(fromSlot)] = c->nowUs;
				}
			}
			self->DeliverFilteredInboundDatagramLocked(data, len, c->nowUs, fromSlot, c->postLocalStallDrain);
		});

		m_lastPollNetworkUs = nowUs;

		if (rxCount > 0u)
			m_loopWatch.record_net_rx(nowUs);
		if (m_relayActive.load(std::memory_order_acquire) && m_loopWatch.is_armed() &&
		    m_loopWatch.last_cause() != wiiunet::StallCause::kNone)
		{
			outNeedLatchStall = true;
		}

		m_session.tick_network(nowUs);
		FlushOutboxLocked(nowUs);
		UpdateDisconnectedFlagLocked();
		SyncCachedSessionFramesLocked();
		return rxCount;
	}

	size_t WiiuNetAdapter::PollNetwork(uint64_t nowUs, bool holdRx) noexcept
	{
		bool needLatchStall = false;
		size_t rxCount = 0u;
		{
			std::lock_guard ioLk(m_ioMtx);
			rxCount = PollNetworkLocked(nowUs, holdRx, needLatchStall);
		}
		if (needLatchStall)
			LatchLoopWatchStallState(nowUs);
		return rxCount;
	}

	bool WiiuNetAdapter::MaybeSendEarlyInputLocked(int32_t targetFrame, const wiiunet::InputBlob& cur, uint64_t nowUs) noexcept
	{
		if (!m_cfg.enableEarlyInputs || !m_connected.load(std::memory_order_acquire) || !m_transport.is_open())
			return false;
		if (targetFrame <= m_lastConfirmedDamperFrame)
			return false;
		if (!m_earlyDamper.allow_send())
		{
			m_earlyDamper.note_suppressed();
			return false;
		}
		if (m_earlyFilter.TargetFrame() > targetFrame)
			return false;
		if (targetFrame != m_earlyFilter.TargetFrame())
			m_earlyFilter.ResetFrame(targetFrame, m_lastSentLocal.data.data());

		const uint8_t inSize = InputSizeBytes();
		bool isFollowUp = false;
		if (!m_earlyFilter.ShouldSend(static_cast<int64_t>(nowUs) * 1000ll,
		                              cur.data.data(),
		                              wiiunet::EarlyRules::kAllEdges,
		                              isFollowUp))
		{
			return false;
		}

		const uint16_t seq = ++m_earlySeq;
		const uint8_t earlyFlags = ComputeEarlyInputFlags(isFollowUp);
		if (m_session.submit_local_early_input(targetFrame, seq, std::span<const uint8_t>(cur.data.data(), inSize), earlyFlags))
		{
			m_lastEarlyPayload = cur;
			m_lastEarlyTargetFrame = targetFrame;
			m_hasLastEarly = true;
			m_suggestionsSent++;
			FlushOutboxLocked(nowUs);
			return true;
		}
		return false;
	}

	bool WiiuNetAdapter::MaybeSendEarlyInput(int32_t targetFrame, const PadInput& sampled, uint64_t nowUs) noexcept
	{
		if (!m_cfg.enableEarlyInputs || !m_connected.load(std::memory_order_acquire))
			return false;
		const auto mode = static_cast<WiiuNetWireMode>(m_cachedWireMode.load(std::memory_order_acquire));
		const bool gcMode = m_cachedGcMode.load(std::memory_order_acquire);
		const uint8_t localPadType = m_cachedLocalPadType.load(std::memory_order_acquire);
		const wiiunet::InputBlob cur = PackPadInputToWiiuNetBlobForPadType(sampled, mode, gcMode, localPadType);
		std::lock_guard ioLk(m_ioMtx);
		return MaybeSendEarlyInputLocked(targetFrame, cur, nowUs);
	}

	bool WiiuNetAdapter::SubmitAsyncEarlyInput(const PadInput& sampled, uint64_t nowUs) noexcept
	{
		if (!m_earlyHookArmed.load(std::memory_order_acquire) ||
		    !m_connected.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire) ||
		    m_stopRequested.load(std::memory_order_acquire) ||
		    m_stallStartUs.load(std::memory_order_acquire) != 0u)
		{
			return false;
		}

		const auto mode = static_cast<WiiuNetWireMode>(m_cachedWireMode.load(std::memory_order_acquire));
		const bool gcMode = m_cachedGcMode.load(std::memory_order_acquire);
		const uint8_t localPadType = m_cachedLocalPadType.load(std::memory_order_acquire);
		const uint64_t periodUs = static_cast<uint64_t>(std::max<uint32_t>(
			m_cachedPeriodUs.load(std::memory_order_acquire), 1000u));
		const wiiunet::InputBlob cur = PackPadInputToWiiuNetBlobForPadType(sampled, mode, gcMode, localPadType);

		std::lock_guard ioLk(m_ioMtx);
		if (!m_earlyHookArmed.load(std::memory_order_acquire) ||
		    !m_cfg.enableEarlyInputs ||
		    !m_connected.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire) ||
		    m_stopRequested.load(std::memory_order_acquire) ||
		    !m_frame0LiveInputSubmitted ||
		    m_inFrame0Barrier ||
		    !m_transport.is_open())
		{
			return false;
		}

		// BrawlOnline InputSuggest.cpp:147: reject stale controller reports stamped strictly
		// before the game thread's newest live input read so older pre-read states never
		// overwrite upcoming frame predictions.
		if (m_lastLiveSubmitUs != 0ull && nowUs < m_lastLiveSubmitUs)
		{
			return false;
		}

		int32_t targetFrame = -1;
		if (!ComputeAsyncEarlyTargetFrame(
		        m_session.current_frame(),
		        m_session.config().local_delay,
		        nowUs,
		        m_lastLiveSubmitUs,
		        periodUs,
		        targetFrame))
		{
			return false;
		}

		if (MaybeSendEarlyInputLocked(targetFrame, cur, nowUs))
		{
			m_asyncEarlyInputsSent.fetch_add(1u, std::memory_order_relaxed);
			return true;
		}
		return false;
	}

	void WiiuNetAdapter::ArmDeferredLocalInput(uint64_t targetFrame, uint64_t dueUs) noexcept
	{
		if (m_stopRequested.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire))
		{
			m_deferredLocal.Clear();
			return;
		}
		m_deferredLocal.Arm(targetFrame, dueUs);
	}

	bool WiiuNetAdapter::ShouldCaptureDeferredLocalInputNow(uint64_t nowUs, uint64_t* outTargetFrame) const noexcept
	{
		if (m_stopRequested.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire) ||
		    !m_connected.load(std::memory_order_acquire))
			return false;
		if (!m_deferredLocal.ShouldCaptureInRerun(nowUs))
			return false;
		if (outTargetFrame)
			*outTargetFrame = m_deferredLocal.targetFrame;
		return true;
	}

	bool WiiuNetAdapter::CaptureDeferredLocalInput(const PadInput& input, uint64_t nowUs) noexcept
	{
		if (m_stopRequested.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire) ||
		    !m_connected.load(std::memory_order_acquire))
		{
			m_deferredLocal.Clear();
			return false;
		}
		if (!m_deferredLocal.Capture(input, nowUs))
			return false;
		{
			std::lock_guard ioLk(m_ioMtx);
			m_perf.NoteDeferredMidRerunCapture();
		}
		return true;
	}

	bool WiiuNetAdapter::TakeDeferredLocalInput(uint64_t expectedFrame, PadInput& outInput, uint64_t* outCapturedDueUs) noexcept
	{
		if (outCapturedDueUs)
			*outCapturedDueUs = 0ull;
		if (m_stopRequested.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire) ||
		    !m_connected.load(std::memory_order_acquire))
		{
			m_deferredLocal.Clear();
			return false;
		}
		return m_deferredLocal.TakeCaptured(expectedFrame, outInput, outCapturedDueUs);
	}

	void WiiuNetAdapter::PaceAndSampleSubframe(int32_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal)
	{
		wiiunet::mark_game_thread();
		m_loopWatch.set_phase("pace_wait");
		if (!m_stopRequested.load(std::memory_order_acquire))
			m_pacingTimer.ResetCancel();

		const uint64_t baseUs = static_cast<uint64_t>(m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683u);
		const bool isDisconnected = m_disconnected.load(std::memory_order_acquire);

		// Defense-in-depth: never add a pacing sleep while already stalled on a missing remote packet.
		// Clear g_currentFrameDueNs so the next SampleLocalNetInput() samples live buttons instead of
		// rewinding into historical input_at() using a stale pre-stall due timestamp (#397).
		if (!isDisconnected && m_stallStartUs.load(std::memory_order_acquire) != 0u)
		{
			m_prevFrameRollbackOrStall = true;
			m_liveFrameInheritedOverrun = false;
			m_prevFrameHadSchedule = false;
			m_holdRxActive = false;
			m_deferredLocal.Clear();
			m_lastPaceThrottleSlackUs = 0u;
			m_overrunRecoveryDebtUs = 0u;
			m_nonPrepaidLiveStartUs = 0u;
			m_expectingNonPrepaidLiveStart = false;
			PollNetwork(NowUs(), /*holdRx=*/false);
			Rollback::SetCurrentFrameDueNs(0LL);
			return;
		}

		uint64_t frameStartUs = m_nextFrameWallUs;
		uint64_t frameScheduledDueUs = m_nextFrameWallUs;
		uint64_t periodUs = baseUs;
		int32_t scheduledPaceDeltaUs = 0;
		bool allowPrepaidRollback = false;

		if (m_prepaidResimActive)
		{
			// Pre-paid PacedSleepLead rollback resims finished inside the sleep slack (#324).
			// Absorb minor (< baseUs) overruns into bounded soft-slew recovery debt so Frame N+1
			// bleeds off the phase shift smoothly (<= 500 us/f) instead of snapping back 3-5 ms
			// in one 12-13 ms crunch frame, while preserving true pre-slew scheduledDueUs for
			// PresentHold and steady 59.941 FPS cadence.
			const uint64_t nowUs = NowUs();
			uint64_t resimBurstUs = 0ull;
			if (m_prepaidResimStartUs != 0u && nowUs > m_prepaidResimStartUs && m_prepaidResimFrames > 0u)
			{
				resimBurstUs = nowUs - m_prepaidResimStartUs;
				const double perFrameUs = static_cast<double>(resimBurstUs) /
				                          static_cast<double>(m_prepaidResimFrames);
				if (std::isfinite(perFrameUs) && perFrameUs > 0.0)
				{
					m_emaResimUs = std::clamp(m_emaResimUs * 0.8 + perFrameUs * 0.2, 200.0, 8000.0);
					const double burstMs = static_cast<double>(resimBurstUs) / 1000.0;
					if (std::isfinite(burstMs) && burstMs > 0.0)
						m_emaBurstMs = std::clamp(m_emaBurstMs * 0.85 + burstMs * 0.15, 2.0, 15.5);
				}
			}
			int32_t livePaceDeltaUs = 0;
			bool followingNow = false;
			double speedScaleNow = 1.0;
			double audioSlowRate = 1.0;
			{
				std::lock_guard ioLk(m_ioMtx);
				if (resimBurstUs > 0ull)
					m_perf.RecordResimUs(resimBurstUs);
				if (!isDisconnected)
				{
					livePaceDeltaUs = m_session.recommended_pace_delta_us();
					followingNow = m_session.following_peer();
					speedScaleNow = followingNow ? std::clamp(m_session.recommended_speed_scale(), 0.50, 1.0) : 1.0;
					audioSlowRate = m_audioSlowPaceGate.Update(
						nowUs, followingNow, speedScaleNow, m_session.local_behind(), m_session.local_estimated_fps(), baseUs);
					m_perf.ObserveFramesAhead(m_session.stats().frames_ahead);
				}
				else
				{
					m_audioSlowPaceGate.Reset();
				}
			}
			g_activeSlowPaceRate.store(audioSlowRate, std::memory_order_release);

			const PrepaidDeferredRecovery rec = ResolvePrepaidDeferredDueUs(
				nowUs, m_pendingLiveDueUs, baseUs, m_pendingLivePaceDeltaUs, livePaceDeltaUs, m_overrunRecoveryDebtUs);
			const uint32_t executedPrepaidFrames = m_prepaidResimFrames;
			if (executedPrepaidFrames > 0u)
			{
				std::lock_guard ioLk(m_ioMtx);
				m_perf.NotePrepaidBurst(rec.overran, rec.severeClamp);
			}
			if (rec.severeClamp)
				m_overrunRecoveryDebtUs = 0ull;
			else if (rec.addedOverrunDebtUs > 0ull)
				m_overrunRecoveryDebtUs += rec.addedOverrunDebtUs;
			const uint64_t preservedPeriod = (m_pendingLivePeriodUs > 0ull) ? m_pendingLivePeriodUs : baseUs;
			m_prepaidResimActive = false;
			m_prepaidResimStartUs = 0u;
			m_prepaidResimFrames = 0u;
			m_nextFrameWallUs = rec.nextFrameWallUs;
			frameScheduledDueUs = rec.scheduledDueUs;
			m_pendingLiveDueUs = 0u;
			m_pendingLivePeriodUs = baseUs;
			m_pendingLivePaceDeltaUs = 0;
			frameStartUs = (m_nextFrameWallUs > preservedPeriod) ? (m_nextFrameWallUs - preservedPeriod) : nowUs;
			periodUs = preservedPeriod;
			scheduledPaceDeltaUs = livePaceDeltaUs;
			m_prevFrameNominalPeriodUs = preservedPeriod;
			m_prevFrameHadSchedule = true;
			m_prevFrameRollbackOrStall = ShouldExcludePrepaidFromOwnLate(rec.overran, executedPrepaidFrames);
			m_liveFrameInheritedOverrun = false;
			m_holdRxActive = false;
			if (rec.overran)
				m_lastPaceThrottleSlackUs = 0u;
			allowPrepaidRollback = !isDisconnected && !rec.overran &&
			                       !m_deferredLocal.captured && (m_prepaidFlushesThisFrame < 2u);
		}
		else
		{
			// BrawlOnline-parity own-late tracking (LATE_MS = 2.0ms): measure whether the
			// just-finished live frame missed its pacing deadline without a rollback/stall,
			// so slow PCs set local_behind_ + fps_hint and peers engage smooth peer_follow.
			m_prepaidFlushesThisFrame = 0u;
			m_deferredLocal.Clear();
			m_lastPaceThrottleSlackUs = 0u;
			const uint64_t nonPrepaidLiveStartUs = m_nonPrepaidLiveStartUs;
			m_nonPrepaidLiveStartUs = 0u;
			m_expectingNonPrepaidLiveStart = false;
			const uint64_t nowEntryUs = NowUs();
			int hardStallFrames = 0;
			bool discreteCatchup = false;
			bool followingNow = false;
			double speedScaleNow = 1.0;
			double audioSlowRate = 1.0;
			int32_t paceDeltaUs = 0;
			int32_t entryCurrentFrame = 0;
			bool entryNeedLatch = false;
			bool prevWasRollbackOrStall = false;
			{
				std::lock_guard ioLk(m_ioMtx);
				entryCurrentFrame = m_session.current_frame();
				prevWasRollbackOrStall = m_prevFrameRollbackOrStall;
				if (!isDisconnected && m_prevFrameHadSchedule && entryCurrentFrame > 0)
				{
					const uint64_t effectiveDueUs = ComputeEffectiveOwnLateDueUs(
						m_nextFrameWallUs, m_lastLiveFrameStartUs, m_liveFrameInheritedOverrun);
					const bool ownLate = IsLocalFrameOwnLateUs(
						nowEntryUs, effectiveDueUs, m_prevFrameNominalPeriodUs, baseUs, m_prevFrameRollbackOrStall);
					m_session.note_local_frame_timing(ownLate, nowEntryUs);
				}
				m_prevFrameRollbackOrStall = false;
				m_liveFrameInheritedOverrun = false;

				// Drain any tail-deferred RX packets immediately at the start of the sleep slack
				// so PacedSleepLead can pre-pay their rollback before the next frame deadline.
				m_holdRxActive = false;
				if (!isDisconnected)
					(void)PollNetworkLocked(nowEntryUs, /*holdRx=*/false, entryNeedLatch);

				hardStallFrames = isDisconnected ? 0 : m_session.recommended_hard_sync_stall_frames();
				discreteCatchup = !isDisconnected && (hardStallFrames <= 0) && m_session.consume_discrete_catchup_frame();
				followingNow = !isDisconnected && m_session.following_peer();
				speedScaleNow = followingNow ? std::clamp(m_session.recommended_speed_scale(), 0.50, 1.0) : 1.0;
				if (isDisconnected)
				{
					m_audioSlowPaceGate.Reset();
					audioSlowRate = 1.0;
				}
				else
				{
					audioSlowRate = m_audioSlowPaceGate.Update(
						nowEntryUs, followingNow, speedScaleNow, m_session.local_behind(), m_session.local_estimated_fps(), baseUs);
				}
				paceDeltaUs = isDisconnected ? 0 : m_session.recommended_pace_delta_us();
				entryCurrentFrame = m_session.current_frame();
				if (!isDisconnected)
				{
					m_perf.ObserveFramesAhead(m_session.stats().frames_ahead);
					if (discreteCatchup)
						m_perf.NoteDiscreteCatchup();
					if (followingNow && speedScaleNow < 0.999)
						m_perf.NoteSlowPaceFrame();
				}
			}
			if (entryNeedLatch)
				LatchLoopWatchStallState(nowEntryUs);

			g_activeSlowPaceRate.store(audioSlowRate, std::memory_order_release);
			scheduledPaceDeltaUs = paceDeltaUs;
			periodUs = isDisconnected
				? baseUs
				: ComputePacedFramePeriodUs(
					baseUs,
					followingNow,
					speedScaleNow,
					paceDeltaUs,
					hardStallFrames,
					discreteCatchup);

			if (discreteCatchup || periodUs == 0ull)
			{
				const uint64_t now = NowUs();
				if (!m_disconnected.load(std::memory_order_acquire))
					PollNetwork(now, /*holdRx=*/false);
				m_nextFrameWallUs = now;
				m_lastLiveFrameStartUs = now;
				m_lastPaceThrottleSlackUs = 0u;
				m_overrunRecoveryDebtUs = 0u;
				m_prevFrameHadSchedule = false;
				m_prevFrameRollbackOrStall = true;
				m_liveFrameInheritedOverrun = false;
				Rollback::SetCurrentFrameDueNs(static_cast<int64_t>(m_nextFrameWallUs) * 1000LL);
				return;
			}

			const bool inSpecialPace = isDisconnected || (hardStallFrames > 0) ||
			                           (followingNow && speedScaleNow < 0.999);
			if (inSpecialPace)
			{
				m_overrunRecoveryDebtUs = 0u;
			}
			else
			{
				// Soft-slew recovery for non-prepaid rollback bursts whose resimulation shifted
				// live Frame N start past m_nextFrameWallUs: absorb up to bounded debt headroom
				// so Frame N+1 recovers smoothly instead of snapping back in one 12-13 ms frame.
				if (nonPrepaidLiveStartUs > m_nextFrameWallUs)
				{
					const uint64_t shiftUs = nonPrepaidLiveStartUs - m_nextFrameWallUs;
					if (shiftUs <= baseUs)
					{
						const uint64_t absorbedUs =
							AbsorbOverrunRecoveryDebtUs(m_overrunRecoveryDebtUs, shiftUs, baseUs);
						m_nextFrameWallUs += absorbedUs;
					}
				}
				if (m_overrunRecoveryDebtUs > 0ull)
				{
					periodUs = ApplyOverrunRecoverySlewUs(
						periodUs, baseUs, paceDeltaUs, m_overrunRecoveryDebtUs);
				}
			}

			frameStartUs = m_nextFrameWallUs;
			m_nextFrameWallUs += periodUs;
			const uint64_t now0 = NowUs();
			if (isDisconnected)
			{
				// Disconnected banner pacing: re-anchor stale pre-disconnect timestamps directly to
				// now0 so each post-disconnect banner frame paces smoothly at full 59.94 Hz.
				if (now0 > m_nextFrameWallUs)
					m_nextFrameWallUs = now0;
			}
			else if (now0 > m_nextFrameWallUs + baseUs)
			{
				m_nextFrameWallUs = now0;
				m_overrunRecoveryDebtUs = 0u;
			}
			frameScheduledDueUs = m_nextFrameWallUs;
			m_liveFrameInheritedOverrun = prevWasRollbackOrStall && (now0 > m_nextFrameWallUs);
			m_prevFrameNominalPeriodUs = periodUs;
			m_prevFrameHadSchedule = true;
			allowPrepaidRollback = !isDisconnected && (entryCurrentFrame > 0);
		}

		while (!m_stopRequested.load(std::memory_order_acquire))
		{
			const uint64_t now = NowUs();
			const uint64_t remUs = (m_nextFrameWallUs > now) ? (m_nextFrameWallUs - now) : 0ull;
			bool shouldSampleEarly = false;
			int32_t earlyTargetFrame = -1;
			double earlyPhase = 0.0;
			bool triggerPrepaid = false;
			uint64_t wakeTargetUs = m_nextFrameWallUs;

			if (!m_disconnected.load(std::memory_order_acquire))
			{
				bool needLatchStall = false;
				{
					std::lock_guard ioLk(m_ioMtx);
					LateRxDeferralInput hri{};
					hri.remNs = static_cast<int64_t>(remUs) * 1000LL;
					hri.emaBurstMs = m_emaBurstMs;
					hri.overrideDeferMs = m_deferLateRxMsOverride;
					hri.currentFrame = m_session.current_frame();
					hri.confirmedFrame = m_session.confirmed_frame();
					hri.maxRollback = std::clamp(m_cfg.maxRollback, 1, wiiunet::kMaxRollbackFrames);
					hri.pendingRollbackFrames = m_session.pending_rollback_frames();
					hri.soakMode = false;
					hri.anyPeerDisconnected = m_session.any_peer_disconnected();
					m_holdRxActive = UpdateHoldRxLatch(m_holdRxActive, hri);

					(void)PollNetworkLocked(now, m_holdRxActive, needLatchStall);
					if (!m_deferredLocal.captured && m_cfg.enableEarlyInputs && sampleLocal && periodUs > 0u)
					{
						earlyPhase = std::clamp(
							(now > frameStartUs) ? static_cast<double>(now - frameStartUs) / static_cast<double>(periodUs) : 0.0,
							0.0, 0.99);
						if (earlyPhase >= 0.05)
						{
							earlyTargetFrame =
								ComputeEarlyInputTargetFrame(m_session.current_frame(), m_session.config().local_delay);
							shouldSampleEarly = true;
						}
					}

					// PacedSleepLead: pre-pay pending rollback restore + resims inside the frame
					// sleep slack instead of spiking the live frame deadline. In 2P matches once
					// LatteThread has finished publishing live Frame N-1, trigger immediately to
					// use 100% of remaining sleep slack; while Frame N-1 is still drawing (or in
					// 3P-8P), use burst-aware lead up to 15.5 ms so Frame N-1 renders cleanly.
					if (allowPrepaidRollback && !m_holdRxActive && remUs > 500ull)
					{
						const int32_t pendingRb = m_session.pending_rollback_frames();
						const bool prevGpuSwapPending = Rollback::HasPendingLiveFrameGpuSwap();
						uint64_t leadUs = 0ull;
						if (ResolvePrepaidRollbackWakeUs(
						        m_cfg.numPlayers, pendingRb, remUs, m_emaResimUs, m_emaBurstMs, leadUs, prevGpuSwapPending))
						{
							++m_prepaidFlushesThisFrame;
							m_prepaidRollbackPending.store(true, std::memory_order_release);
							m_pendingLiveDueUs = m_nextFrameWallUs;
							m_pendingLivePeriodUs = periodUs;
							m_pendingLivePaceDeltaUs = scheduledPaceDeltaUs;
							ArmDeferredLocalInput(
								static_cast<uint64_t>(std::max<int32_t>(0, nextInputFrame)),
								m_pendingLiveDueUs);
							triggerPrepaid = true;
						}
						else if (leadUs > 0ull && m_nextFrameWallUs > leadUs)
						{
							wakeTargetUs = std::min<uint64_t>(wakeTargetUs, m_nextFrameWallUs - leadUs);
						}
					}
				}
				if (needLatchStall)
					LatchLoopWatchStallState(now);
				if (shouldSampleEarly)
					MaybeSendEarlyInput(earlyTargetFrame, sampleLocal(earlyPhase), now);
				if (triggerPrepaid)
					break;
			}
			if (remUs == 0ull)
				break;

			const uint64_t waitNow = NowUs();
			if (waitNow >= wakeTargetUs)
				continue;
			const uint64_t remToWakeUs = wakeTargetUs - waitNow;
			const uint64_t sliceUs = ResolvePacingPollSliceUs(
				remToWakeUs, allowPrepaidRollback, m_emaBurstMs, m_pacingTimer.IsHighResolution());
			if (sliceUs > 0ull)
			{
				// High-resolution CPU-idle wait (<= 500 us inside the critical pre-overrun window
				// on high-res waitable timers, <= 1 ms elsewhere) so PollNetwork and PacedSleepLead
				// pick up late packets promptly without coarse Sleep/WSAPoll scheduler sawtooth.
				(void)m_pacingTimer.WaitUntilSteadyUs(waitNow + sliceUs, /*spinTailUs=*/0ull, &m_stopRequested);
			}
			else
			{
				// Final sub-millisecond approach: wait CPU-idle down to wakeTargetUs - 400 us,
				// then finish with a short YieldProcessor() tail for <0.05 ms deadline jitter.
				(void)m_pacingTimer.WaitUntilSteadyUs(
					wakeTargetUs,
					HighResPacingTimer::kDefaultPacingSpinTailUs,
					&m_stopRequested);
			}
			const uint64_t afterWaitUs = NowUs();
			if (afterWaitUs > waitNow)
				m_lastPaceThrottleSlackUs += (afterWaitUs - waitNow);
		}
		{
			std::lock_guard ioLk(m_ioMtx);
			if (m_deferredRxCount == 0u)
				m_holdRxActive = false;
		}
		m_lastLiveFrameStartUs = NowUs();
		Rollback::SetCurrentFrameDueNs(static_cast<int64_t>(frameScheduledDueUs) * 1000LL);
	}

	bool WiiuNetAdapter::StepSession(const PadInput& localInput,
	                                 uint64_t nowUs,
	                                 const std::function<bool(int32_t frame)>& onLoad,
	                                 std::vector<WiiuNetAdvanceOp>& outOps,
	                                 bool blockingWait)
	{
		wiiunet::mark_game_thread();
		outOps.clear();
		if (!m_connected.load(std::memory_order_acquire) ||
		    m_stopRequested.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire))
			return false;

		// PacedSleepLead pre-pay path: execute pending rollback resims BEFORE sampling/submitting
		// this live frame's input, then PaceAndSampleSubframe finishes waiting the remaining slack.
		if (m_prepaidRollbackPending.load(std::memory_order_acquire))
		{
			const uint64_t rbStartUs = blockingWait ? NowUs() : nowUs;
			if (TryFlushPrepaidRollback(rbStartUs, onLoad, outOps))
				return true;
			// If onLoad failed inside FlushPendingRollback, m_disconnected is now true: fail closed
			// rather than falling through to submit localInput on a torn-down session.
			if (m_disconnected.load(std::memory_order_acquire) ||
			    m_stopRequested.load(std::memory_order_acquire))
				return false;
		}
		// Once we proceed to submit a live frame, any unconsumed deferred live-wait latch is
		// complete and must not carry over into the next frame's PaceAndSampleSubframe().
		if (m_prepaidResimActive)
		{
			m_prepaidResimActive = false;
			m_prepaidResimStartUs = 0u;
			m_prepaidResimFrames = 0u;
			m_prepaidFlushesThisFrame = 0u;
			m_pendingLiveDueUs = 0u;
		}
		m_deferredLocal.Clear();

		const wiiunet::InputBlob localBlob = PackPadInputToWiiuNetBlobForPadType(
			localInput, m_cfg.mode, m_cfg.gcMode, SlotPadType(m_cfg.localSlot));
		bool enterFrame0Barrier = false;
		{
			std::lock_guard ioLk(m_ioMtx);
			const bool isFirstLiveSubmit = !m_frame0LiveInputSubmitted;
			m_frame0LiveInputSubmitted = true;
			const int32_t localTargetFrame =
				ComputeEarlyInputTargetFrame(m_session.current_frame(), m_session.config().local_delay);
			const bool isNewTargetFrame = (localTargetFrame > m_lastConfirmedDamperFrame);
			if (isNewTargetFrame)
			{
				// Strictly read-only analog trigger chatter diagnostic (rapid 1->0->1 <= 6f
				// without digital click) for [RollbackPerf]; never modifies localInput or localBlob.
				bool lAnalog = false;
				bool lDigital = false;
				bool rAnalog = false;
				bool rDigital = false;
				if (localInput.hasRawGC)
				{
					lAnalog = (wiiunet::smash4::retail_clamp_trigger(localInput.rawGC.triggerL) >= wiiunet::smash4::kTriggerLine);
					rAnalog = (wiiunet::smash4::retail_clamp_trigger(localInput.rawGC.triggerR) >= wiiunet::smash4::kTriggerLine);
					lDigital = ((localInput.rawGC.buttons & GameCube::BTN_L) != 0u);
					rDigital = ((localInput.rawGC.buttons & GameCube::BTN_R) != 0u);
				}
				else if (m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad)
				{
					const auto unpacked = wiiunet::smash4::unpack_smash4_blob(localBlob);
					lAnalog = (unpacked.tl >= wiiunet::smash4::kTriggerLine);
					rAnalog = (unpacked.tr >= wiiunet::smash4::kTriggerLine);
					lDigital = ((unpacked.buttons & wiiunet::smash4::kBtnL) != 0u);
					rDigital = ((unpacked.buttons & wiiunet::smash4::kBtnR) != 0u);
				}
				m_perf.ObserveTriggerChatter(lAnalog, lDigital, rAnalog, rDigital);

				if (m_cfg.enableEarlyInputs)
				{
					const uint8_t* sentEarlyPtr =
						(m_hasLastEarly && m_lastEarlyTargetFrame == localTargetFrame)
							? m_lastEarlyPayload.data.data()
							: nullptr;
					m_earlyDamper.on_frame_confirmed(
						m_lastSentLocal.data.data(),
						sentEarlyPtr,
						localBlob.data.data(),
						m_prevFrameRolledBack);
				}
				m_lastSentLocal = localBlob;
				m_lastConfirmedDamperFrame = localTargetFrame;
				m_hasLastEarly = false;
				m_lastEarlyTargetFrame = -1;
			}
			const int32_t prevSubmitted = m_session.last_local_submitted_frame();
			m_session.submit_local_input(localBlob, nowUs);
			if (isNewTargetFrame && localTargetFrame >= 0)
			{
				if (prevSubmitted >= 0 && localTargetFrame > prevSubmitted + 1)
				{
					for (int32_t fillF = prevSubmitted + 1; fillF < localTargetFrame; ++fillF)
					{
						Rollback::RecordDelayedLocalMappedVpadHold(
							static_cast<uint64_t>(fillF),
							m_lastLocalRawMappedVpad);
					}
				}
				Rollback::RecordDelayedLocalMappedVpadHold(
					static_cast<uint64_t>(localTargetFrame),
					localInput.rawMappedVpadButtons);
				m_lastLocalRawMappedVpad = localInput.rawMappedVpadButtons;
			}
			m_lastLiveSubmitUs = nowUs;
			FlushOutboxLocked(nowUs);
			if (isFirstLiveSubmit)
				SendFrame0ReadySignalLocked(nowUs);
			enterFrame0Barrier = (m_frame0BarrierPending && m_framesSimulated == 0u && blockingWait);
			if (enterFrame0Barrier)
			{
				m_frame0BarrierPending = false;
				m_inFrame0Barrier = true;
				m_earlyHookArmed.store(false, std::memory_order_release);
			}
			else if (m_cfg.enableEarlyInputs)
			{
				m_earlyHookArmed.store(true, std::memory_order_release);
			}
			SyncCachedSessionFramesLocked();
		}

		// Frame-0 Ready Barrier (matching 4glory-jit live_rollback.cpp:2690-2766):
		// wait until all remote peers actually enter Frame 0 (confirmed frame 0 AND either
		// explicit kSetupActionFrame0Ready or a frame beyond any pre-seeded delay leak from
		// older 0.3.18 peers) before starting the 59.94 Hz pacing clock so asymmetric
		// BattleScene / g_cow.Init load latency never triggers a Frame 11 rollback-wall freeze.
		if (enterFrame0Barrier)
		{
			m_loopWatch.set_phase("frame0_barrier");
			const uint64_t barrierStartUs = NowUs();
			m_stallStartUs.store(barrierStartUs, std::memory_order_release);
			const uint64_t barrierTimeoutUs = ComputeFrame0BarrierTimeoutUs(m_cfg.disconnectTimeoutUs);
			const auto barrierRelay = SnapshotRelay();
			bool barrierTimedOut = false;
			uint64_t lastReadyResendUs = barrierStartUs;
			uint64_t lastWatchBeatUs = barrierStartUs;
			bool peerDiscAtBarrier = false;
			while (!m_stopRequested.load(std::memory_order_acquire))
			{
				bool allMissingTransportAlive = false;
				const uint64_t curUs = NowUs();
				const uint64_t elapsedUs = (curUs > barrierStartUs) ? (curUs - barrierStartUs) : 0u;
				{
					std::lock_guard ioLk(m_ioMtx);
					if (AllRemotePeersFrame0ReadyLocked())
						break;
					allMissingTransportAlive = AllMissingPeersTransportAliveLocked(curUs, barrierRelay);
				}
				// BrawlOnline #770: downgrade Voice QoS DSCP to BestEffort if countdown/Frame-0
				// peer wait reaches >= 500ms so DSCP-policing routers stop dropping packets.
				if (!m_qosDowngradedForStall && elapsedUs >= 500'000ull)
				{
					m_qosDowngradedForStall = true;
					DowngradeQos();
				}
				if (ShouldTimeoutFrame0Barrier(elapsedUs, barrierTimeoutUs, allMissingTransportAlive))
				{
					barrierTimedOut = true;
					break;
				}
				if (curUs >= lastReadyResendUs + 25'000ull)
				{
					std::lock_guard ioLk(m_ioMtx);
					SendFrame0ReadySignalLocked(curUs);
					lastReadyResendUs = curUs;
				}
				if (curUs >= lastWatchBeatUs + 50'000ull)
				{
					RecordLoopWatchBeat(curUs, 0u, 0u, "frame0_barrier");
					lastWatchBeatUs = curUs;
				}
				bool needLatch = false;
				bool barrierDone = false;
				{
					std::lock_guard ioLk(m_ioMtx);
					// While missing peers remain actively alive on transport below the live ceiling,
					// refresh RollbackSession peer liveness so asymmetric Game 2 BattleScene / shader
					// compilation loads do not trip RollbackSession's shorter 8s gameplay silence timer.
					if (allMissingTransportAlive && elapsedUs < kFrame0BarrierLiveTransportMaxTimeoutUs)
						RefreshLiveMissingPeersLocked(curUs, barrierRelay);
					(void)PollNetworkLocked(curUs, /*holdRx=*/false, needLatch);
					peerDiscAtBarrier = m_session.any_peer_disconnected();
					barrierDone = AllRemotePeersFrame0ReadyLocked() || peerDiscAtBarrier;
				}
				if (needLatch)
					LatchLoopWatchStallState(curUs);
				if (barrierDone)
					break;
				m_transport.wait_readable(1);
			}
			const uint64_t doneUs = NowUs();
			{
				std::lock_guard ioLk(m_ioMtx);
				m_inFrame0Barrier = false;
				peerDiscAtBarrier = peerDiscAtBarrier || m_session.any_peer_disconnected();
			}
			ClearStallStart(doneUs);
			if (peerDiscAtBarrier || barrierTimedOut)
			{
				m_disconnected.store(true, std::memory_order_release);
				m_lastError = barrierTimedOut ? "frame 0 barrier timeout" : "remote peer disconnected at frame 0";
				return false;
			}
			// Live match Frame 0 is now synchronized across all peers: end menu/load grace so
			// in-match direct-to-relay failover uses the snappy 1500ms gameplay threshold.
			SetMenuLoadGrace(false);
			m_nextFrameWallUs = doneUs;
			m_lastLiveFrameStartUs = doneUs;
			m_overrunRecoveryDebtUs = 0u;
			m_nonPrepaidLiveStartUs = 0u;
			m_expectingNonPrepaidLiveStart = false;
			Rollback::SetCurrentFrameDueNs(static_cast<int64_t>(doneUs) * 1000LL);
			m_prevFrameNominalPeriodUs = m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683ull;
			m_prevFrameHadSchedule = false;
			m_prevFrameRollbackOrStall = false;
			m_liveFrameInheritedOverrun = false;
			{
				std::lock_guard ioLk(m_ioMtx);
				m_frame0BarrierDoneUs = doneUs;
				m_frame0BarrierCompleted = true;
				m_lastFrame0BarrierWaitUs = (doneUs >= barrierStartUs) ? (doneUs - barrierStartUs) : 0u;
				m_lastLiveSubmitUs = doneUs;
				if (m_cfg.enableEarlyInputs)
					m_earlyHookArmed.store(true, std::memory_order_release);
			}
			RecordLoopWatchBeat(doneUs, 0u, 0u, "frame0_ready");
		}
		else if (m_framesSimulated == 0u)
		{
			SetMenuLoadGrace(false);
		}

		m_loopWatch.set_phase("step_wait");
		const uint64_t existingStallStart = m_stallStartUs.load(std::memory_order_acquire);
		const uint64_t stallStartUs = (existingStallStart != 0u) ? existingStallStart : nowUs;
		bool stallingRecorded = (existingStallStart != 0u);
		wiiunet::StepPlan plan{};
		uint64_t lastCurUs = nowUs;
		while (!m_stopRequested.load(std::memory_order_acquire))
		{
			const uint64_t curUs = blockingWait ? NowUs() : nowUs;
			lastCurUs = curUs;
			bool needLatch = false;
			bool peerDisc = false;
			{
				std::lock_guard ioLk(m_ioMtx);
				(void)PollNetworkLocked(curUs, /*holdRx=*/m_holdRxActive, needLatch);
				plan = m_session.plan_step(curUs, /*allow_advance=*/true);
				// Stall failsafe: if hold_rx deferred any packet and we are stalling or disconnected,
				// release hold_rx immediately, drain deferred packets, and re-plan without sleeping.
				if (m_holdRxActive && (plan.step_count == 0 || plan.stalled || m_session.any_peer_disconnected()))
				{
					m_holdRxActive = false;
					bool needLatch2 = false;
					(void)PollNetworkLocked(curUs, /*holdRx=*/false, needLatch2);
					needLatch = needLatch || needLatch2;
					plan = m_session.plan_step(curUs, /*allow_advance=*/true);
				}
				FlushOutboxLocked(curUs);
				peerDisc = m_session.any_peer_disconnected();
				if (plan.step_count > 0 && plan.advance_new_frame)
					m_lastLiveSubmitUs = curUs;
				SyncCachedSessionFramesLocked();
			}
			if (needLatch)
				LatchLoopWatchStallState(curUs);

			// Never drop a rollback plan while stalled: RollbackSession::plan_step already consumed
			// peer.first_mispredicted_frame and updated simulated[] when step_count > 0. Execute
			// those resimulation steps immediately and only advance m_framesSimulated when a new
			// live frame is planned (plan.advance_new_frame == true).
			if (plan.step_count > 0)
			{
				if (!plan.stalled)
				{
					if (stallingRecorded)
						ClearStallStart(curUs);
				}
				else if (!stallingRecorded)
				{
					stallingRecorded = true;
					m_stallStartUs.store(stallStartUs, std::memory_order_release);
				}
				break;
			}

			if (peerDisc)
			{
				ClearStallStart(curUs);
				m_postMatchFastDetachTimedOut.store(false, std::memory_order_release);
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
				m_stallWaits++;
			}
			// BrawlOnline #770: downgrade Voice QoS DSCP to BestEffort when mid-match peer
			// input wait reaches >= 500ms (independent of relay control ping/ack traffic).
			if (!m_qosDowngradedForStall && curUs > stallStartUs && (curUs - stallStartUs) >= 500'000ull)
			{
				m_qosDowngradedForStall = true;
				DowngradeQos();
			}
			const uint64_t postMatchCapUs = m_postMatchStallTimeoutUs.load(std::memory_order_acquire);
			const uint64_t effectiveTimeoutUs =
				(postMatchCapUs > 0u && (m_cfg.disconnectTimeoutUs == 0u || postMatchCapUs < m_cfg.disconnectTimeoutUs))
					? postMatchCapUs
					: m_cfg.disconnectTimeoutUs;
			if (effectiveTimeoutUs > 0u && curUs > stallStartUs && (curUs - stallStartUs) >= effectiveTimeoutUs)
			{
				ClearStallStart(curUs);
				const bool isPostMatchFastDetach =
					(postMatchCapUs > 0u && effectiveTimeoutUs == postMatchCapUs);
				m_postMatchFastDetachTimedOut.store(isPostMatchFastDetach, std::memory_order_release);
				m_disconnected.store(true, std::memory_order_release);
				m_lastError = isPostMatchFastDetach
					? "post-match rollback fast-detach timeout"
					: "rollback stall watchdog timeout";
				return false;
			}
			m_transport.wait_readable(1);
		}
		if (stallingRecorded && !plan.stalled)
		{
			ClearStallStart(lastCurUs);
			// Reset pacing baseline after a network stall so the remote wait never counts as own_late.
			m_nextFrameWallUs = lastCurUs;
			m_lastLiveFrameStartUs = lastCurUs;
			m_overrunRecoveryDebtUs = 0u;
			m_nonPrepaidLiveStartUs = 0u;
			m_expectingNonPrepaidLiveStart = false;
			Rollback::SetCurrentFrameDueNs(static_cast<int64_t>(lastCurUs) * 1000LL);
			m_prevFrameHadSchedule = false;
		}
		if (plan.need_rollback || plan.stalled || stallingRecorded)
			m_prevFrameRollbackOrStall = true;
		m_prevFrameRolledBack = plan.need_rollback;
		m_nonPrepaidLiveStartUs = 0u;
		m_expectingNonPrepaidLiveStart =
			plan.need_rollback && (plan.resim_count > 0) && plan.advance_new_frame;

		if (m_stopRequested.load(std::memory_order_acquire) || plan.step_count <= 0)
			return false;

		if (plan.need_rollback && onLoad)
		{
			const uint64_t rbLoadStartUs = blockingWait ? NowUs() : lastCurUs;
			if (!onLoad(plan.rollback_target_frame))
			{
				m_lastError = "failed to restore rollback snapshot";
				m_disconnected.store(true, std::memory_order_release);
				return false;
			}
			const uint64_t rbLoadEndUs = blockingWait ? NowUs() : lastCurUs;
			if (rbLoadEndUs >= rbLoadStartUs)
			{
				std::lock_guard ioLk(m_ioMtx);
				m_perf.RecordResimUs(rbLoadEndUs - rbLoadStartUs);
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
				UnpackWiiuNetBlobToPadInputForPadType(step.slots[static_cast<size_t>(s)],
				                                      m_cfg.mode, m_cfg.gcMode, SlotPadType(s),
				                                      op.inputs[static_cast<size_t>(s)],
				                                      op.gcInputs[static_cast<size_t>(s)]);
			}
			outOps.push_back(op);
		}

		if (plan.advance_new_frame)
		{
			m_framesSimulated++;
			const uint64_t boundaryUs = blockingWait ? NowUs() : lastCurUs;
			if (m_lastLiveFrameBoundaryUs != 0u && boundaryUs > m_lastLiveFrameBoundaryUs)
			{
				std::lock_guard ioLk(m_ioMtx);
				m_perf.RecordFrameWallUs(boundaryUs - m_lastLiveFrameBoundaryUs);
			}
			m_lastLiveFrameBoundaryUs = boundaryUs;
		}
		RecordLoopWatchBeat(
			lastCurUs,
			static_cast<uint32_t>(std::max<int32_t>(0, m_cachedCurrentFrame.load(std::memory_order_acquire))),
			static_cast<uint32_t>(std::max<int32_t>(0, plan.resim_count)),
			plan.need_rollback ? "rollback" : "live");
		return !outOps.empty();
	}

	bool WiiuNetAdapter::TryFlushPrepaidRollback(uint64_t nowUs,
	                                             const std::function<bool(int32_t frame)>& onLoad,
	                                             std::vector<WiiuNetAdvanceOp>& outOps)
	{
		wiiunet::mark_game_thread();
		outOps.clear();
		if (!m_prepaidRollbackPending.exchange(false, std::memory_order_acq_rel))
			return false;
		if (!m_connected.load(std::memory_order_acquire) ||
		    m_stopRequested.load(std::memory_order_acquire) ||
		    m_disconnected.load(std::memory_order_acquire))
		{
			m_prepaidResimActive = false;
			m_prepaidResimStartUs = 0u;
			m_prepaidResimFrames = 0u;
			m_prepaidFlushesThisFrame = 0u;
			m_pendingLiveDueUs = 0u;
			m_deferredLocal.Clear();
			return false;
		}
		if (FlushPendingRollback(nowUs, onLoad, outOps))
		{
			m_prepaidResimActive = true;
			m_prepaidResimStartUs = nowUs;
			m_prepaidResimFrames = static_cast<uint32_t>(outOps.size());
			return true;
		}
		if (ShouldFinishPendingPrepaidLiveWait(
		        /*flushed=*/false,
		        m_disconnected.load(std::memory_order_acquire),
		        m_stopRequested.load(std::memory_order_acquire),
		        m_pendingLiveDueUs,
		        nowUs))
		{
			// Misprediction resolved before flush: keep m_pendingLiveDueUs armed so the caller
			// finishes waiting the remaining sleep slack instead of sampling 1-12 ms early (#397).
			m_prepaidResimActive = true;
			m_prepaidResimStartUs = 0u;
			m_prepaidResimFrames = 0u;
			m_prepaidFlushesThisFrame = 0u;
			return false;
		}
		m_prepaidResimActive = false;
		m_prepaidResimStartUs = 0u;
		m_prepaidResimFrames = 0u;
		m_pendingLiveDueUs = 0u;
		m_deferredLocal.Clear();
		return false;
	}

	bool WiiuNetAdapter::FlushPendingRollback(uint64_t nowUs,
	                                          const std::function<bool(int32_t frame)>& onLoad,
	                                          std::vector<WiiuNetAdvanceOp>& outOps)
	{
		wiiunet::mark_game_thread();
		outOps.clear();
		if (!m_connected.load(std::memory_order_acquire))
			return false;
		wiiunet::StepPlan plan{};
		bool needLatch = false;
		{
			std::lock_guard ioLk(m_ioMtx);
			m_holdRxActive = false;
			(void)PollNetworkLocked(nowUs, /*holdRx=*/false, needLatch);
			plan = m_session.plan_step(nowUs, /*allow_advance=*/false);
			FlushOutboxLocked(nowUs);
			SyncCachedSessionFramesLocked();
		}
		if (needLatch)
			LatchLoopWatchStallState(nowUs);
		if (!plan.need_rollback || plan.step_count <= 0)
			return false;
		if (onLoad && !onLoad(plan.rollback_target_frame))
		{
			m_lastError = "failed to restore rollback snapshot";
			m_disconnected.store(true, std::memory_order_release);
			return false;
		}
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
				UnpackWiiuNetBlobToPadInputForPadType(step.slots[static_cast<size_t>(s)],
				                                      m_cfg.mode, m_cfg.gcMode, SlotPadType(s),
				                                      op.inputs[static_cast<size_t>(s)],
				                                      op.gcInputs[static_cast<size_t>(s)]);
			}
			outOps.push_back(op);
		}
		if (!outOps.empty())
		{
			m_prevFrameRolledBack = true;
			RecordLoopWatchBeat(
				nowUs,
				static_cast<uint32_t>(std::max<int32_t>(0, m_cachedCurrentFrame.load(std::memory_order_acquire))),
				static_cast<uint32_t>(outOps.size()),
				"prepaid_rollback");
		}
		return !outOps.empty();
	}

	void WiiuNetAdapter::SubmitFrameChecksum(int32_t frame, uint64_t stateHash, uint32_t gameplayCrc, uint64_t nowUs) noexcept
	{
		if (!m_connected.load(std::memory_order_acquire))
			return;
		std::lock_guard ioLk(m_ioMtx);
		m_session.record_confirmed_checksum(frame, stateHash, gameplayCrc);
		FlushOutboxLocked(nowUs);
	}

	bool WiiuNetAdapter::ResetForNextMatchPreserveTransport(
		uint32_t nextMatchIndex,
		uint64_t nextMatchSeed,
		bool /*isSaltyRunback*/,
		const std::array<uint8_t, wiiunet::kMaxPlayers>* nextSlotPadTypes,
		std::optional<uint8_t> nextGcSlotMask) noexcept
	{
		m_earlyHookArmed.store(false, std::memory_order_release);
		const uint64_t nowUs = NowUs();
		{
			std::lock_guard ioLk(m_ioMtx);
			if (!m_transport.is_open())
				return false;
			m_matchIndex = nextMatchIndex;
			m_cfg.localSessionSeed = nextMatchSeed;
			m_handshake.negotiated_session_seed = nextMatchSeed;
			m_handshake.has_session_seed = true;
			if (nextSlotPadTypes != nullptr)
				m_cfg.slotPadTypes = *nextSlotPadTypes;
			if (nextGcSlotMask.has_value())
				m_cfg.gcMode = (*nextGcSlotMask != 0u);
			else if (nextSlotPadTypes != nullptr)
			{
				bool anyNonNativeKpad = false;
				for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
				{
					if (!smash4_online::is_native_kpad_pad_type_u8(m_cfg.slotPadTypes[static_cast<size_t>(s)]))
					{
						anyNonNativeKpad = true;
						break;
					}
				}
				m_cfg.gcMode = anyNonNativeKpad;
			}

			wiiunet::SessionConfig scfg = m_session.config();
			scfg.local_delay = std::clamp(m_cfg.localDelay, 0, wiiunet::kMaxLocalDelay);
			scfg.classifier = ActiveClassifier();
			m_session.reset(scfg);
			ResetLastWiiuNetDesyncDiagnostics();
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s != m_cfg.localSlot)
					m_session.set_peer_capabilities(s, m_handshake.peer_caps[static_cast<size_t>(s)]);
			}

			m_lastSentLocal = wiiunet::InputBlob{};
			m_lastEarlyPayload = wiiunet::InputBlob{};
			const EarlySuggestRuleMode earlyRuleMode = m_cfg.earlyRuleMode.value_or(
				ResolveLiveEarlySuggestRuleMode(m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad));
			m_earlyFilter.Configure(InputSizeBytes(), LocalEarlyClassifier(), earlyRuleMode);
			m_earlyFilter.ResetFrame(-1, m_lastSentLocal.data.data());
			m_earlyDamper.configure(InputSizeBytes(), LocalEarlyClassifier());
			m_earlyDamper.reset();
			m_earlySeq = 0u;
			m_hasLastEarly = false;
			m_lastEarlyTargetFrame = -1;
			m_lastConfirmedDamperFrame = -1;
			m_lastLocalRawMappedVpad = 0u;
			m_prevFrameRolledBack = false;
			m_framesSimulated = 0u;
			m_frame0BarrierPending = false;
			m_inFrame0Barrier = false;
			m_frame0BarrierCompleted = false;
			m_frame0LiveInputSubmitted = false;
			m_frame0BarrierDoneUs = 0u;
			m_lastFrame0BarrierWaitUs = 0u;
			m_peerFrame0Ready.fill(false);
			m_preMatchSeededMaxFrame.fill(-1);
			m_peerLastTransportRxUs.fill(0u);
			m_stallStartUs.store(0u, std::memory_order_release);
			m_stallWaits = 0u;
			m_suggestionsSent = 0u;
			m_asyncEarlyInputsSent.store(0u, std::memory_order_release);
			m_rxSetupActions.clear();
			m_hasCachedBarrierAck = false;
			m_cachedBarrierAckLen = 0u;
			m_deferredRxHead = 0u;
			m_deferredRxCount = 0u;
			m_deferredEarlyPeeks = 0u;
			m_holdRxActive = false;
			m_effectiveLocalDelay.store(scfg.local_delay, std::memory_order_release);
			m_prepaidRollbackPending.store(false, std::memory_order_release);
			m_prepaidResimActive = false;
			m_pendingLiveDueUs = 0u;
			m_pendingLivePeriodUs = m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683ull;
			m_pendingLivePaceDeltaUs = 0;
			m_prepaidResimStartUs = 0u;
			m_prepaidResimFrames = 0u;
			m_prepaidFlushesThisFrame = 0u;
			m_deferredLocal.Clear();
			m_lastLiveSubmitUs = 0u;
			m_lastLiveFrameBoundaryUs = 0u;
			m_perf.Reset();
			Rollback::ResetLivePresentTelemetry();
			m_nextFrameWallUs = nowUs;
			m_lastLiveFrameStartUs = nowUs;
			m_lastPaceThrottleSlackUs = 0u;
			m_overrunRecoveryDebtUs = 0u;
			m_nonPrepaidLiveStartUs = 0u;
			m_expectingNonPrepaidLiveStart = false;
			m_prevFrameNominalPeriodUs = m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683ull;
			m_prevFrameHadSchedule = false;
			m_prevFrameRollbackOrStall = false;
			m_liveFrameInheritedOverrun = false;
			m_lastPollNetworkUs = nowUs;
			m_cachedWireMode.store(static_cast<uint8_t>(m_cfg.mode), std::memory_order_release);
			m_cachedGcMode.store(m_cfg.gcMode, std::memory_order_release);
			m_cachedLocalPadType.store(SlotPadType(m_cfg.localSlot), std::memory_order_release);
			m_cachedPeriodUs.store(m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683u, std::memory_order_release);
			m_audioSlowPaceGate.Reset();
			SyncCachedSessionFramesLocked();
		}
		Rollback::SetCurrentFrameDueNs(0LL);
		if (auto relay = SnapshotRelay())
		{
			relay->set_menu_load_grace(true);
			relay->refresh_direct_liveness_for_next_match(nowUs);
		}
		m_pacingTimer.ResetCancel();
		m_loopWatch.arm(nowUs);
		m_loopWatch.set_phase("next_match");
		g_activeSlowPaceRate.store(1.0, std::memory_order_release);
		ResetLoopWatchLatch(nowUs, m_loopWatch.stall_report_count());
		m_stopRequested.store(false, std::memory_order_release);
		m_disconnected.store(false, std::memory_order_release);
		m_postMatchFastDetachTimedOut.store(false, std::memory_order_release);
		m_connected.store(true, std::memory_order_release);
		m_sessionReady.store(true, std::memory_order_release);
		return true;
	}

	void WiiuNetAdapter::SetMenuLoadGrace(bool enabled) noexcept
	{
		if (auto relay = SnapshotRelay())
			relay->set_menu_load_grace(enabled);
	}

	bool WiiuNetAdapter::MenuLoadGrace() const noexcept
	{
		if (auto relay = SnapshotRelay())
			return relay->menu_load_grace();
		return false;
	}

	bool WiiuNetAdapter::AllMissingPeersTransportAliveLocked(
		uint64_t nowUs,
		const std::shared_ptr<wiiunet::RelayClient>& relay) const noexcept
	{
		const auto st = m_session.stats();
		bool anyMissing = false;
		for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
		{
			if (s == m_cfg.localSlot)
				continue;
			const auto& peer = st.peers[static_cast<size_t>(s)];
			if (!peer.connected || peer.disconnected)
				continue;
			const bool peerReady =
				m_peerFrame0Ready[static_cast<size_t>(s)] ||
				(peer.last_confirmed_frame >= 0 &&
				 peer.last_confirmed_frame > m_preMatchSeededMaxFrame[static_cast<size_t>(s)]);
			if (peerReady)
				continue;
			anyMissing = true;
			const uint64_t adapterRxUs = m_peerLastTransportRxUs[static_cast<size_t>(s)];
			const uint64_t relayRxUs = relay ? relay->peer_last_liveness_rx_us(s) : 0u;
			const uint64_t latestRxUs = (relayRxUs > adapterRxUs) ? relayRxUs : adapterRxUs;
			if (latestRxUs == 0u || nowUs < latestRxUs ||
			    (nowUs - latestRxUs) > kFrame0BarrierLivenessFreshUs)
			{
				return false;
			}
		}
		return anyMissing;
	}

	void WiiuNetAdapter::RefreshLiveMissingPeersLocked(
		uint64_t nowUs,
		const std::shared_ptr<wiiunet::RelayClient>& relay) noexcept
	{
		const auto st = m_session.stats();
		for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
		{
			if (s == m_cfg.localSlot)
				continue;
			const auto& peer = st.peers[static_cast<size_t>(s)];
			if (!peer.connected || peer.disconnected)
				continue;
			const bool peerReady =
				m_peerFrame0Ready[static_cast<size_t>(s)] ||
				(peer.last_confirmed_frame >= 0 &&
				 peer.last_confirmed_frame > m_preMatchSeededMaxFrame[static_cast<size_t>(s)]);
			if (peerReady)
				continue;
			const uint64_t adapterRxUs = m_peerLastTransportRxUs[static_cast<size_t>(s)];
			const uint64_t relayRxUs = relay ? relay->peer_last_liveness_rx_us(s) : 0u;
			const uint64_t latestRxUs = (relayRxUs > adapterRxUs) ? relayRxUs : adapterRxUs;
			if (latestRxUs != 0u && nowUs >= latestRxUs &&
			    (nowUs - latestRxUs) <= kFrame0BarrierLivenessFreshUs)
			{
				m_session.refresh_peer_liveness(s, nowUs);
			}
		}
	}

	bool WiiuNetAdapter::UpdateLocalDelayBeforeStart(int delay) noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		const int clamped = std::clamp(delay, 0, wiiunet::kMaxLocalDelay);
		m_cfg.localDelay = clamped;
		if (!m_connected.load(std::memory_order_acquire))
		{
			m_effectiveLocalDelay.store(clamped, std::memory_order_release);
			return true;
		}
		if (m_framesSimulated > 0u)
			return false;
		const bool ok = m_session.set_local_delay_before_start(clamped);
		if (ok)
			m_effectiveLocalDelay.store(clamped, std::memory_order_release);
		return ok;
	}

	bool WiiuNetAdapter::ApplyLiveDelay(int delay) noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		const int clamped = std::clamp(delay, 0, wiiunet::kMaxLocalDelay);
		m_cfg.localDelay = clamped;
		if (!m_connected.load(std::memory_order_acquire))
		{
			m_effectiveLocalDelay.store(clamped, std::memory_order_release);
			return true;
		}
		if (m_disconnected.load(std::memory_order_acquire) ||
		    m_stopRequested.load(std::memory_order_acquire))
		{
			return false;
		}
		const int prevDelay = m_session.config().local_delay;
		const bool ok = (m_framesSimulated == 0u && !m_frame0LiveInputSubmitted)
			? m_session.set_local_delay_before_start(clamped)
			: m_session.set_local_delay(clamped);
		if (!ok)
			return false;
		m_effectiveLocalDelay.store(clamped, std::memory_order_release);
		if (clamped != prevDelay)
		{
			m_hasLastEarly = false;
			m_lastEarlyTargetFrame = -1;
			const int32_t nextTarget = ComputeEarlyInputTargetFrame(m_session.current_frame(), clamped);
			m_earlyFilter.ResetFrame(nextTarget, m_lastSentLocal.data.data());
			const int32_t lastSub = m_session.last_local_submitted_frame();
			if (lastSub > m_lastConfirmedDamperFrame)
				m_lastConfirmedDamperFrame = lastSub;
		}
		return true;
	}

	double WiiuNetAdapter::ActiveSlowPaceRate() noexcept
	{
		const double r = g_activeSlowPaceRate.load(std::memory_order_acquire);
		return (std::isfinite(r) && r > 0.0) ? std::clamp(r, 0.50, 1.0) : 1.0;
	}

	WiiuNetSlowPeerTelemetry WiiuNetAdapter::SlowPeerTelemetry() const noexcept
	{
		WiiuNetSlowPeerTelemetry t{};
		t.connected = IsConnected();
		t.localSlot = m_cfg.localSlot;
		t.numPlayers = std::clamp(m_cfg.numPlayers, 2, wiiunet::kMaxPlayers);
		if (!m_connected.load(std::memory_order_acquire))
			return t;
		wiiunet::SessionStats st{};
		{
			std::lock_guard ioLk(m_ioMtx);
			st = m_session.stats();
		}
		t.localBehind = st.local_behind;
		t.followingPeer = st.following_peer;
		t.remoteBehindMask = st.remote_behind_mask;
		t.slowestPeerSlot = st.slowest_peer_slot;
		t.slowestPeerFps = st.slowest_peer_fps;
		t.followSpeed = st.follow_speed;
		t.ownLateFrames = st.own_late_frames;
		t.followedFrames = st.followed_frames;
		t.qualityCause = st.quality_cause;
		for (int s = 0; s < t.numPlayers && s < wiiunet::kMaxPlayers; ++s)
		{
			const auto& src = st.peers[static_cast<size_t>(s)];
			auto& dst = t.peers[static_cast<size_t>(s)];
			dst.connected = src.connected;
			dst.behindKnown = src.behind_known;
			dst.behind = src.behind;
			dst.inferredBehind = src.inferred_behind;
			dst.fpsHint = src.fps_hint;
			dst.observedFps = src.observed_fps;
		}
		return t;
	}

	bool WiiuNetAdapter::SampleVerifiedPeerRttAndJitterForSlot(int remoteSlot, float& outRttMs, float& outJitterMs) const noexcept
	{
		outRttMs = 0.0f;
		outJitterMs = 0.0f;
		if (!m_connected.load(std::memory_order_acquire))
			return false;
		if (remoteSlot < 0 || remoteSlot >= m_cfg.numPlayers || remoteSlot >= wiiunet::kMaxPlayers ||
		    remoteSlot == m_cfg.localSlot)
		{
			return false;
		}
		wiiunet::SessionStats st{};
		{
			std::lock_guard ioLk(m_ioMtx);
			st = m_session.stats();
		}
		const auto& ps = st.peers[static_cast<size_t>(remoteSlot)];
		if (ps.connected && ps.rtt_ms > 0.0f && std::isfinite(ps.rtt_ms))
		{
			outRttMs = ps.rtt_ms;
			outJitterMs = (ps.jitter_ms > 0.0f && std::isfinite(ps.jitter_ms)) ? ps.jitter_ms : 0.0f;
			return true;
		}
		// Fallback to verified 2-leg RelayClient RTT (direct P2P or 2-leg S4RP relayed e2e).
		// NEVER use 1-leg ActiveRelayRttMs() and NEVER accept 0ms!
		if (m_relayActive.load(std::memory_order_acquire))
		{
			if (auto r = SnapshotRelay())
			{
				const auto route = r->peer_route(remoteSlot);
				uint16_t rttMs = 0xFFFFu;
				if (route == wiiunet::RelayRouteKind::kDirectP2P || route == wiiunet::RelayRouteKind::kDirectIPv6)
					rttMs = r->peer_direct_rtt_ms(remoteSlot);
				else if (route == wiiunet::RelayRouteKind::kRegionalRelay)
					rttMs = r->peer_relayed_rtt_ms(remoteSlot);
				if (rttMs != 0xFFFFu && rttMs > 0u)
				{
					outRttMs = static_cast<float>(rttMs);
					outJitterMs = 0.0f;
					return true;
				}
			}
		}
		return false;
	}

	float WiiuNetAdapter::SampleVerifiedPeerRttMs() const noexcept
	{
		if (!m_connected.load(std::memory_order_acquire))
			return 0.0f;
		float worstRtt = 0.0f;
		for (int i = 0; i < m_cfg.numPlayers && i < wiiunet::kMaxPlayers; ++i)
		{
			if (i == m_cfg.localSlot)
				continue;
			float rtt = 0.0f;
			float jit = 0.0f;
			if (SampleVerifiedPeerRttAndJitterForSlot(i, rtt, jit) && rtt > worstRtt)
				worstRtt = rtt;
		}
		return worstRtt;
	}

	float WiiuNetAdapter::SampleVerifiedPeerJitterMs() const noexcept
	{
		if (!m_connected.load(std::memory_order_acquire))
			return 0.0f;
		wiiunet::SessionStats st{};
		{
			std::lock_guard ioLk(m_ioMtx);
			st = m_session.stats();
		}
		float worstJitter = 0.0f;
		for (int i = 0; i < m_cfg.numPlayers && i < wiiunet::kMaxPlayers; ++i)
		{
			if (i == m_cfg.localSlot)
				continue;
			const float j = st.peers[static_cast<size_t>(i)].jitter_ms;
			if (j > worstJitter && std::isfinite(j))
				worstJitter = j;
		}
		return worstJitter;
	}

	float WiiuNetAdapter::MeasurePreMatchRttAndJitterMs(uint32_t maxWaitMs, float& outJitterMs) noexcept
	{
		outJitterMs = 0.0f;
		if (!m_connected.load(std::memory_order_acquire) || m_stopRequested.load(std::memory_order_acquire))
			return 0.0f;

		const uint64_t startUs = NowUs();
		const uint32_t clampedWaitMs = std::min<uint32_t>(maxWaitMs, 1000u);
		const uint64_t deadlineUs = startUs + static_cast<uint64_t>(clampedWaitMs) * 1000ull;
		const int numPlayers = std::clamp(m_cfg.numPlayers, 2, wiiunet::kMaxPlayers);
		// Wait for >= 5 real kPong round-trips per active remote peer (driven by RollbackSession's
		// 85ms pre-Frame-0 ping cadence, comfortably > 50ms PongFilter) instead of fake-resampling
		// a cached single-pong RTT before Ping #2 is ever sent!
		constexpr uint32_t kTargetPreMatchPongs = 5u;

		while (!m_stopRequested.load(std::memory_order_acquire) &&
		       !m_disconnected.load(std::memory_order_acquire))
		{
			const uint64_t nowUs = NowUs();
			PollNetwork(nowUs);
			const auto st = SessionStats();
			int activeRemotes = 0;
			int readyRemotes = 0;
			for (int s = 0; s < numPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const auto& ps = st.peers[static_cast<size_t>(s)];
				if (!ps.connected || ps.disconnected)
					continue;
				++activeRemotes;
				if (ps.pong_samples >= kTargetPreMatchPongs && ps.rtt_ms > 0.0f && std::isfinite(ps.rtt_ms))
					++readyRemotes;
			}
			if (activeRemotes > 0 && readyRemotes >= activeRemotes)
				break;
			if (nowUs >= deadlineUs)
				break;
			(void)m_transport.wait_readable(2);
		}

		// Record any pre-seeded delay frames leaked by older (0.3.18) peers during
		// pre-match probing so frame0_barrier cannot be bypassed before the peer loads.
		if (!m_frame0LiveInputSubmitted)
		{
			const auto preSt = SessionStats();
			for (int s = 0; s < numPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const int32_t cf = preSt.peers[static_cast<size_t>(s)].last_confirmed_frame;
				if (cf >= 0 && cf <= 6)
					m_preMatchSeededMaxFrame[static_cast<size_t>(s)] = std::max(m_preMatchSeededMaxFrame[static_cast<size_t>(s)], cf);
			}
		}

		// Select the worst active remote peer by effective P95 RTT (rtt + 2 * max(jitter, 3ms))
		// across ALL peers so multi-peer worst-link selection matches ComputeEffectiveLocalDelay.
		float worstScore = -1.0f;
		float worstRtt = 0.0f;
		float worstJit = 0.0f;
		for (int s = 0; s < numPlayers; ++s)
		{
			if (s == m_cfg.localSlot)
				continue;
			float rtt = 0.0f;
			float jit = 0.0f;
			if (!SampleVerifiedPeerRttAndJitterForSlot(s, rtt, jit))
				continue;
			const float safeJit = (std::isfinite(jit) && jit > 0.0f) ? std::clamp(jit, 0.0f, 150.0f) : 0.0f;
			const float score = rtt + 2.0f * std::max(safeJit, 3.0f);
			if (score > worstScore)
			{
				worstScore = score;
				worstRtt = rtt;
				worstJit = jit;
			}
		}
		outJitterMs = (std::isfinite(worstJit) && worstJit > 0.0f) ? worstJit : 0.0f;
		return (std::isfinite(worstRtt) && worstRtt > 0.0f) ? worstRtt : 0.0f;
	}

	float WiiuNetAdapter::MeasurePreMatchRttMs(uint32_t maxWaitMs) noexcept
	{
		float ignoredJitter = 0.0f;
		return MeasurePreMatchRttAndJitterMs(maxWaitMs, ignoredJitter);
	}

	bool WiiuNetAdapter::SendGameSetupActionLocked(uint8_t actionKind,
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
		wp.setup_match_index = ResolveDesyncActionOutboundMatchIndex(actionKind, matchIndex, m_matchIndex);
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
		const int numP = std::clamp(m_cfg.numPlayers, 0, wiiunet::kMaxPlayers);
		for (int slot = 0; slot < numP; ++slot)
		{
			if (slot == m_cfg.localSlot)
				continue;
			if (m_transport.send_to_slot(slot, buf.data(), outLen, nowUs))
				sentAny = true;
		}
		m_transport.flush_outgoing(nowUs);
		return sentAny;
	}

	bool WiiuNetAdapter::SendGameSetupAction(uint8_t actionKind,
	                                         uint8_t targetSlot,
	                                         std::span<const uint8_t> payload,
	                                         uint32_t matchIndex,
	                                         uint64_t nowUs,
	                                         uint32_t setupSeq) noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		return SendGameSetupActionLocked(actionKind, targetSlot, payload, matchIndex, nowUs, setupSeq);
	}

	bool WiiuNetAdapter::SendRawWirePacketToSlot(int targetSlot, const wiiunet::WirePacket& wp, uint64_t nowUs) noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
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
		std::lock_guard ioLk(m_ioMtx);
		if (!m_transport.is_open())
			return false;
		std::array<uint8_t, wiiunet::kMaxDatagramBytes> buf{};
		size_t outLen = 0u;
		if (!wiiunet::encode_wire_packet(wp, buf, outLen, InputSizeBytes()))
			return false;
		bool sentAny = false;
		const int numP = std::clamp(m_cfg.numPlayers, 0, wiiunet::kMaxPlayers);
		for (int slot = 0; slot < numP; ++slot)
		{
			if (slot == m_cfg.localSlot)
				continue;
			if (m_transport.send_to_slot(slot, buf.data(), outLen, nowUs, true))
				sentAny = true;
		}
		m_transport.flush_outgoing(nowUs);
		return sentAny;
	}

	bool WiiuNetAdapter::RecvRawWirePacket(wiiunet::WirePacket& outPkt, int& outFromSlot, uint64_t nowUs) noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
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
		std::lock_guard ioLk(m_ioMtx);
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
		std::lock_guard ioLk(m_ioMtx);
		m_hasCachedBarrierAck = false;
		m_cachedBarrierAckLen = 0u;
	}

	void WiiuNetAdapter::PreparePreservedTransportForFrame0() noexcept
	{
		m_earlyHookArmed.store(false, std::memory_order_release);
		const uint64_t nowUs = NowUs();
		{
			std::lock_guard ioLk(m_ioMtx);
			m_nextFrameWallUs = nowUs;
			m_lastLiveFrameStartUs = nowUs;
			m_lastPaceThrottleSlackUs = 0u;
			m_overrunRecoveryDebtUs = 0u;
			m_nonPrepaidLiveStartUs = 0u;
			m_expectingNonPrepaidLiveStart = false;
			m_prevFrameNominalPeriodUs = m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683ull;
			m_prevFrameHadSchedule = false;
			m_prevFrameRollbackOrStall = false;
			m_liveFrameInheritedOverrun = false;
			m_frame0BarrierPending = true;
			m_inFrame0Barrier = false;
			m_frame0BarrierCompleted = false;
			m_frame0BarrierDoneUs = 0u;
			m_lastFrame0BarrierWaitUs = 0u;
			m_deferredRxHead = 0u;
			m_deferredRxCount = 0u;
			m_holdRxActive = false;
			m_prepaidRollbackPending.store(false, std::memory_order_release);
			m_prepaidResimActive = false;
			m_prepaidResimStartUs = 0u;
			m_prepaidResimFrames = 0u;
			m_prepaidFlushesThisFrame = 0u;
			m_pendingLiveDueUs = 0u;
			m_pendingLivePeriodUs = m_cfg.nominalFramePeriodUs > 0u ? m_cfg.nominalFramePeriodUs : 16683ull;
			m_pendingLivePaceDeltaUs = 0;
			m_deferredLocal.Clear();
			m_lastLiveSubmitUs = 0u;
			m_lastLiveFrameBoundaryUs = 0u;
			m_perf.Reset();
			Rollback::ResetLivePresentTelemetry();
		}
		Rollback::SetCurrentFrameDueNs(0LL);
		m_pacingTimer.ResetCancel();
		m_loopWatch.arm(nowUs);
		m_loopWatch.set_phase("frame0_prepare");
		ResetLoopWatchLatch(nowUs, m_loopWatch.stall_report_count());
		m_disconnected.store(false, std::memory_order_release);
		m_postMatchFastDetachTimedOut.store(false, std::memory_order_release);
		m_stopRequested.store(false, std::memory_order_release);
		if (m_connected.load(std::memory_order_acquire))
			m_sessionReady.store(true, std::memory_order_release);
	}

	size_t WiiuNetAdapter::DrainReceivedSetupActions(std::vector<ReceivedSetupAction>& out)
	{
		out.clear();
		std::lock_guard ioLk(m_ioMtx);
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
		{
			std::lock_guard ioLk(m_ioMtx);
			if (!m_session.get_confirmed_frame_inputs(frame, blobs))
				return false;
		}
		const int n = std::min(m_cfg.numPlayers, wiiunet::kMaxPlayers);
		for (int s = 0; s < n; ++s)
		{
			if (m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad)
			{
				const uint8_t pt = SlotPadType(s);
				if (smash4_online::is_native_kpad_pad_type_u8(pt))
				{
					auto kpad = smash4_online::unpack_smash4_kpad_blob(blobs.slots[static_cast<size_t>(s)]);
					smash4_online::canonicalize_smash4_kpad(kpad, static_cast<smash4_online::PadType>(pt));
					outButtons[static_cast<size_t>(s)] = kpad.wpad_hold;
				}
				else
				{
					const auto pad = wiiunet::smash4::unpack_smash4_blob(blobs.slots[static_cast<size_t>(s)]);
					outButtons[static_cast<size_t>(s)] = pad.buttons;
				}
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
		{
			std::lock_guard ioLk(m_ioMtx);
			if (!m_session.get_confirmed_frame_inputs(frame, blobs))
				return false;
		}
		const int n = std::clamp(m_cfg.numPlayers, 1, wiiunet::kMaxPlayers);
		uint32_t inCrc = 0u;
		for (int s = 0; s < n; ++s)
		{
			const auto& blob = blobs.slots[static_cast<size_t>(s)];
			wiiunet::smash4::Smash4Pad pad{};
			uint8_t raw[wiiunet::smash4::kSmash4WireStride]{};
			if (m_cfg.mode == WiiuNetWireMode::Smash4CrossplayHpad)
			{
				const uint8_t pt = SlotPadType(s);
				if (smash4_online::is_native_kpad_pad_type_u8(pt))
				{
					auto kpad = smash4_online::unpack_smash4_kpad_blob(blob);
					smash4_online::canonicalize_smash4_kpad(kpad, static_cast<smash4_online::PadType>(pt));
					pad = smash4_online::smash4_kpad_to_replay_pad(kpad);
					smash4_online::pack_smash4_kpad(kpad, raw);
				}
				else
				{
					pad = wiiunet::smash4::unpack_smash4_blob(blob);
					wiiunet::smash4::pack_smash4_pad(pad, raw);
				}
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
				wiiunet::smash4::pack_smash4_pad(pad, raw);
			}
			outPads[static_cast<size_t>(s)] = pad;
			outFlags[static_cast<size_t>(s)] = blob.flags;
			raw[wiiunet::smash4::kSmash4InputSize] = blob.flags;
			inCrc = wiiunet::crc32(raw, sizeof(raw), inCrc);
		}
		outInputCrc = inCrc;
		return true;
	}

	uint64_t WiiuNetAdapter::CurrentStallMs() const noexcept
	{
		return CurrentStallMsAt(NowUs());
	}

	WiiuNetAdapterStats WiiuNetAdapter::AdapterStats() const noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		const auto ss = m_session.stats();
		const auto ts = m_transport.stats();
		WiiuNetAdapterStats out{};
		out.framesSimulated = m_framesSimulated;
		out.rollbacksTriggered = ss.total_rollbacks;
		out.rollbackFramesTotal = ss.total_resim_frames;
		out.maxRollbackDepth = ss.max_rollback_depth;
		out.stallWaits = m_stallWaits;
		out.stallPolls = ss.total_stalls;
		out.packetsSent = ts.datagrams_tx;
		out.packetsReceived = ts.datagrams_rx;
		out.suggestionsSent = m_suggestionsSent;
		out.suggestionsReceived = ss.early_piggyback_packets_rx;
		for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
		{
			if (s != m_cfg.localSlot)
				out.suggestionsReceived += ss.peers[static_cast<size_t>(s)].early_predictions_used;
		}
		const auto& di = m_session.desync_info();
		if (di.detected)
			RecordLatchedDesyncInfo(di.frame, di.peer_slot);
		out.desyncsDetected = di.detected ? 1u : 0u;
		return out;
	}

	RollbackPerfSnapshot WiiuNetAdapter::PerfSnapshot() const noexcept
	{
		std::lock_guard ioLk(m_ioMtx);
		return m_perf.Snapshot();
	}
}
