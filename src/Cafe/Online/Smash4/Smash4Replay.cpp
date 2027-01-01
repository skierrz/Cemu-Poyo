#include "Cafe/Online/Smash4/Smash4Replay.h"
#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/OS/libs/TCL/TCL.h"
#include "config/LaunchSettings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "smash4_online/clip_encoder.h"
#include "smash4_online/clip_recorder.h"
#include "smash4_online/kpad_codec.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/nametag_filter.h"
#include "smash4_online/replay_format.h"
#endif

namespace Smash4Online
{
	using namespace Detail;

	namespace
	{
		void PackPadSlot(uint8_t out[64], bool isGc, const Rollback::PadInput& vp, const GameCube::PadStatus& gc) noexcept
		{
			std::memset(out, 0, 64);
			out[0] = 'S';
			if (isGc)
			{
				out[1] = 1u;
				std::memcpy(out + 2, &gc.buttons, sizeof(gc.buttons));
				out[4] = gc.stickX;
				out[5] = gc.stickY;
				out[6] = gc.cStickX;
				out[7] = gc.cStickY;
				out[8] = gc.triggerL;
				out[9] = gc.triggerR;
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			else if (vp.hasRawKpad)
			{
				const bool isNunchuk = smash4_online::is_kpad_nunchuk_dev_type(vp.kpadDevType);
				out[1] = isNunchuk ? 3u : 2u;
				smash4_online::Smash4Kpad kpad{};
				kpad.wpad_hold = vp.kpadHold;
				kpad.fs_sx = smash4_online::quantize_kpad_fs_stick(vp.kpadFsStickX);
				kpad.fs_sy = smash4_online::quantize_kpad_fs_stick(vp.kpadFsStickY);
				kpad.acc_speed_q8 = smash4_online::quantize_kpad_acc_speed(vp.kpadAccSpeed);
				kpad.acc_x_q7 = smash4_online::quantize_kpad_acc_axis(vp.kpadAccX);
				kpad.acc_y_q7 = smash4_online::quantize_kpad_acc_axis(vp.kpadAccY);
				kpad.acc_vert_x_q7 = smash4_online::quantize_kpad_acc_vert_x(vp.kpadAccVertX);
				smash4_online::canonicalize_smash4_kpad(
					kpad, isNunchuk ? smash4_online::PadType::kNunchuk : smash4_online::PadType::kWiimote);
				smash4_online::pack_smash4_kpad(kpad, out + 2);
			}
#endif
			else
			{
				out[1] = 0u;
				std::memcpy(out + 2, &vp.buttons, sizeof(vp.buttons));
				std::memcpy(out + 6, &vp.lx, sizeof(float));
				std::memcpy(out + 10, &vp.ly, sizeof(float));
				std::memcpy(out + 14, &vp.rx, sizeof(float));
				std::memcpy(out + 18, &vp.ry, sizeof(float));
				std::memcpy(out + 22, &vp.triggerL, sizeof(float));
				std::memcpy(out + 26, &vp.triggerR, sizeof(float));
			}
		}

		void UnpackPadSlot(const uint8_t in[64], bool& isGcOut, Rollback::PadInput& vpOut, GameCube::PadStatus& gcOut) noexcept
		{
			vpOut = {};
			gcOut = GameCube::PadStatus::Neutral();
			isGcOut = false;
			if (in[0] != 'S')
				return;
			const uint8_t tag = in[1];
			isGcOut = (tag == 1u);
			if (isGcOut)
			{
				std::memcpy(&gcOut.buttons, in + 2, sizeof(gcOut.buttons));
				gcOut.stickX = in[4];
				gcOut.stickY = in[5];
				gcOut.cStickX = in[6];
				gcOut.cStickY = in[7];
				gcOut.triggerL = in[8];
				gcOut.triggerR = in[9];
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			else if (tag == 2u || tag == 3u)
			{
				const bool isNunchuk = (tag == 3u);
				smash4_online::Smash4Kpad kpad = smash4_online::unpack_smash4_kpad(in + 2);
				smash4_online::canonicalize_smash4_kpad(
					kpad, isNunchuk ? smash4_online::PadType::kNunchuk : smash4_online::PadType::kWiimote);
				vpOut.hasRawKpad = true;
				vpOut.kpadDevType = isNunchuk ? smash4_online::kWpadDevFreestyle : smash4_online::kWpadDevCore;
				vpOut.kpadHold = kpad.wpad_hold;
				vpOut.kpadFsStickX = smash4_online::dequantize_kpad_fs_stick(kpad.fs_sx);
				vpOut.kpadFsStickY = smash4_online::dequantize_kpad_fs_stick(kpad.fs_sy);
				vpOut.kpadAccSpeed = smash4_online::dequantize_kpad_acc_speed(kpad.acc_speed_q8);
				vpOut.kpadAccX = smash4_online::dequantize_kpad_acc_axis(kpad.acc_x_q7);
				vpOut.kpadAccY = smash4_online::dequantize_kpad_acc_axis(kpad.acc_y_q7);
				vpOut.kpadAccVertX = smash4_online::dequantize_kpad_acc_vert_x(kpad.acc_vert_x_q7);
				vpOut.lx = vpOut.kpadFsStickX;
				vpOut.ly = vpOut.kpadFsStickY;
			}
#endif
			else
			{
				auto sanitizeAxis = [](float v) noexcept -> float {
					return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
				};
				auto sanitizeTrigger = [](float v) noexcept -> float {
					return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
				};
				std::memcpy(&vpOut.buttons, in + 2, sizeof(vpOut.buttons));
				float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f, tl = 0.0f, tr = 0.0f;
				std::memcpy(&lx, in + 6, sizeof(float));
				std::memcpy(&ly, in + 10, sizeof(float));
				std::memcpy(&rx, in + 14, sizeof(float));
				std::memcpy(&ry, in + 18, sizeof(float));
				std::memcpy(&tl, in + 22, sizeof(float));
				std::memcpy(&tr, in + 26, sizeof(float));
				vpOut.lx = sanitizeAxis(lx);
				vpOut.ly = sanitizeAxis(ly);
				vpOut.rx = sanitizeAxis(rx);
				vpOut.ry = sanitizeAxis(ry);
				vpOut.triggerL = sanitizeTrigger(tl);
				vpOut.triggerR = sanitizeTrigger(tr);
			}
		}

		std::string BytesToHex(const uint8_t* data, size_t n)
		{
			static constexpr char kHex[] = "0123456789abcdef";
			std::string s;
			s.resize(n * 2);
			for (size_t i = 0; i < n; ++i)
			{
				s[i * 2] = kHex[(data[i] >> 4) & 0xFu];
				s[i * 2 + 1] = kHex[data[i] & 0xFu];
			}
			return s;
		}

		void HexToBytes(const std::string& hex, uint8_t* out, size_t maxBytes)
		{
			auto nib = [](char c) -> uint8_t {
				if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
				if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
				if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
				return 0;
			};
			for (size_t i = 0; i < maxBytes && i * 2 + 1 < hex.size(); ++i)
				out[i] = static_cast<uint8_t>((nib(hex[i * 2]) << 4) | nib(hex[i * 2 + 1]));
		}

		uint32_t MapSmash4HpadToVpad(uint16_t hpad) noexcept
		{
			return Rollback::MapGcButtonsToVpadDefault(hpad);
		}

		std::filesystem::path ResolveReplayCommFilePath()
		{
			try
			{
				if (auto comm = LaunchSettings::GetReplayCommFile(); comm.has_value() && !comm->empty())
					return *comm;
			}
			catch (...)
			{
			}
			return {};
		}

		std::filesystem::path ResolvePlaybackStatusFilePath()
		{
			try
			{
				if (auto comm = ResolveReplayCommFilePath(); !comm.empty())
				{
					auto p = comm;
					p += ".status.json";
					return p;
				}
				if (const char* p = std::getenv("FORGLORY_PLAYBACK_STATUS_FILE"); p && p[0])
					return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(p), std::strlen(p)));
				if (const char* p = std::getenv("SM4SHNET_PLAYBACK_STATUS_FILE"); p && p[0])
					return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(p), std::strlen(p)));
				if (auto onlineDir = LaunchSettings::GetBrawlOnlineDir(); onlineDir.has_value() && !onlineDir->empty())
					return *onlineDir / "playback-status.json";
			}
			catch (...)
			{
			}
			return {};
		}

		std::filesystem::path ResolvePlaybackOverlayFilePath()
		{
			try
			{
				if (auto comm = ResolveReplayCommFilePath(); !comm.empty())
				{
					auto p = comm;
					p += ".overlay.json";
					return p;
				}
				if (const char* p = std::getenv("FORGLORY_PLAYBACK_OVERLAY_FILE"); p && p[0])
					return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(p), std::strlen(p)));
				if (auto onlineDir = LaunchSettings::GetBrawlOnlineDir(); onlineDir.has_value() && !onlineDir->empty())
					return *onlineDir / "playback-overlay.json";
			}
			catch (...)
			{
			}
			return {};
		}

		struct SavedClipOutboxEntry
		{
			std::string path;
			int32_t startFrame = 0;
			int32_t endFrame = 0;
		};

		struct RenderRequestOutboxEntry
		{
			uint32_t seq = 0;
			std::string path;
			int32_t startFrame = 0;
			int32_t endFrame = 0;
			bool music = true;
			bool clip = true;
			std::string label;
		};

		struct ReplayOverlayBridgeState
		{
			std::mutex mtx;
			std::vector<ReplayOverlayMark> marks;
			std::vector<ReplayOverlayToast> toasts;
			std::vector<SavedClipOutboxEntry> savedClips;
			std::vector<RenderRequestOutboxEntry> renderRequests;
			uint32_t nextRenderReqSeq = 1;
			uint32_t showRenderSeq = 0;
			std::string showRenderId;
			std::string localToastText;
			uint64_t localToastUntilMs = 0;
			std::atomic<bool> statusDirty{ false };
		};
		ReplayOverlayBridgeState s_overlayBridge{};

		struct CommQueueEntry
		{
			std::string path;
			int32_t startFrame = 0;
			int32_t endFrame = -1;
		};

		struct CommRequestData
		{
			std::string commandId;
			std::string mode = "normal"; // normal | queue | highlights | render
			std::string output;
			int height = 720;
			std::string preset;
			bool music = true;
			std::vector<CommQueueEntry> queue;
			std::vector<ReplayOverlayMark> marks;
		};

		// Cohesive CLI `--replay` / `--replay-comm` / `--render` lifecycle state.
		struct CliReplayLifecycleState
		{
			std::atomic<bool> launched{ false };
			std::atomic<bool> cssTransitionSent{ false };
			std::string lastStatusState;
			uint64_t lastStatusWriteMs = 0u;
			uint64_t lastCommPollMs = 0u;
			uint64_t lastOverlayPollMs = 0u;
			std::string activeCommandId;
			std::string activeMode;
			std::string activeOutput;
			std::string currentReplayPath;
			std::vector<CommQueueEntry> queue;
			size_t queueIndex = 0u;
			size_t renderedCount = 0u;
			bool activeRenderOpen = false;
			bool isCommDriven = false;
			bool commIdleWaiting = false;
		};
		CliReplayLifecycleState s_cliReplay{};

		void WritePlaybackStatusJsonAtomic(const std::string& state,
		                                   const std::string& replayPath,
		                                   int32_t frame,
		                                   uint32_t totalFrames,
		                                   bool paused,
		                                   float speed,
		                                   uint32_t mismatches,
		                                   const std::string& errorMsg = {},
		                                   int32_t clipStart = -1,
		                                   int32_t clipEnd = -1,
		                                   int32_t seekFrom = -1)
		{
			try
			{
				const auto statusPath = ResolvePlaybackStatusFilePath();
				if (statusPath.empty())
					return;
				picojson::object o;
				if (!s_cliReplay.activeCommandId.empty())
					o["commandId"] = picojson::value(s_cliReplay.activeCommandId);
				o["state"] = picojson::value(state);
				if (!replayPath.empty())
					o["replay"] = picojson::value(replayPath);
				o["frame"] = picojson::value(static_cast<double>(std::max<int32_t>(0, frame)));
				o["first_frame"] = picojson::value(0.0);
				o["last_frame"] = picojson::value(static_cast<double>(totalFrames));
				o["totalFrames"] = picojson::value(static_cast<double>(totalFrames));
				o["paused"] = picojson::value(paused);
				o["speed"] = picojson::value(static_cast<double>(speed));
				o["mismatches"] = picojson::value(static_cast<double>(mismatches));
				if (!s_cliReplay.queue.empty())
				{
					o["index"] = picojson::value(static_cast<double>(s_cliReplay.queueIndex));
					o["count"] = picojson::value(static_cast<double>(s_cliReplay.queue.size()));
				}
				if (s_cliReplay.activeMode == "highlights" || s_cliReplay.activeMode == "render")
				{
					o["highlights"] = picojson::value(true);
					if (clipStart >= 0)
						o["clipStart"] = picojson::value(static_cast<double>(clipStart));
					if (clipEnd >= 0)
						o["clipEnd"] = picojson::value(static_cast<double>(clipEnd));
					if (seekFrom >= 0)
						o["seekFrom"] = picojson::value(static_cast<double>(seekFrom));
				}
				if (s_cliReplay.activeMode == "render" || LaunchSettings::RenderModeEnabled())
				{
					o["render"] = picojson::value(true);
					if (!s_cliReplay.activeOutput.empty())
						o["output"] = picojson::value(s_cliReplay.activeOutput);
					o["rendered"] = picojson::value(static_cast<double>(s_cliReplay.renderedCount));
#if defined(ENABLE_4GLORY_PLUGIN)
					o["framesWritten"] = picojson::value(static_cast<double>(smash4_online::global_clip_recorder().frames_written()));
#endif
				}
				if (!errorMsg.empty())
					o["error"] = picojson::value(errorMsg);

				// Append interactive Clip Mode outbox (savedClips, renderRequests, showRender).
				{
					std::lock_guard lk(s_overlayBridge.mtx);
					if (!s_overlayBridge.savedClips.empty())
					{
						picojson::array arr;
						for (const auto& sc : s_overlayBridge.savedClips)
						{
							picojson::object so;
							so["path"] = picojson::value(sc.path);
							so["startFrame"] = picojson::value(static_cast<double>(sc.startFrame));
							so["endFrame"] = picojson::value(static_cast<double>(sc.endFrame));
							arr.emplace_back(std::move(so));
						}
						o["savedClips"] = picojson::value(std::move(arr));
					}
					if (!s_overlayBridge.renderRequests.empty())
					{
						picojson::array arr;
						for (const auto& rr : s_overlayBridge.renderRequests)
						{
							picojson::object ro;
							ro["seq"] = picojson::value(static_cast<double>(rr.seq));
							ro["path"] = picojson::value(rr.path);
							ro["startFrame"] = picojson::value(static_cast<double>(rr.startFrame));
							ro["endFrame"] = picojson::value(static_cast<double>(rr.endFrame));
							ro["music"] = picojson::value(rr.music);
							ro["clip"] = picojson::value(rr.clip);
							if (!rr.label.empty())
								ro["label"] = picojson::value(rr.label);
							arr.emplace_back(std::move(ro));
						}
						o["renderRequests"] = picojson::value(std::move(arr));
					}
					if (s_overlayBridge.showRenderSeq > 0u && !s_overlayBridge.showRenderId.empty())
					{
						picojson::object sr;
						sr["seq"] = picojson::value(static_cast<double>(s_overlayBridge.showRenderSeq));
						sr["id"] = picojson::value(s_overlayBridge.showRenderId);
						o["showRender"] = picojson::value(std::move(sr));
					}
				}
				s_overlayBridge.statusDirty.store(false, std::memory_order_release);

				const std::string body = picojson::value(o).serialize();

				std::error_code ec;
				if (statusPath.has_parent_path())
					std::filesystem::create_directories(statusPath.parent_path(), ec);
				auto tmpPath = statusPath;
				tmpPath += ".tmp";
				{
					std::ofstream out(tmpPath, std::ios::out | std::ios::binary | std::ios::trunc);
					if (!out.is_open())
						return;
					out.write(body.data(), static_cast<std::streamsize>(body.size()));
					out.flush();
					if (!out.good())
						return;
				}
				std::filesystem::rename(tmpPath, statusPath, ec);
				if (ec)
				{
					std::error_code rmEc;
					std::filesystem::remove(statusPath, rmEc);
					ec.clear();
					std::filesystem::rename(tmpPath, statusPath, ec);
					if (ec)
						std::filesystem::remove(tmpPath, rmEc);
				}
			}
			catch (...)
			{
			}
		}

		bool ReadTextFileSmall(const std::filesystem::path& path, std::string& out, size_t maxBytes = 1024u * 1024u)
		{
			std::error_code ec;
			if (!std::filesystem::exists(path, ec) || ec)
				return false;
			std::ifstream in(path, std::ios::in | std::ios::binary);
			if (!in.is_open())
				return false;
			in.seekg(0, std::ios::end);
			const auto sz = in.tellg();
			if (sz <= 0 || static_cast<size_t>(sz) > maxBytes)
				return false;
			in.seekg(0, std::ios::beg);
			out.resize(static_cast<size_t>(sz));
			in.read(out.data(), sz);
			return in.good() || in.eof();
		}

		bool ParseReplayCommFile(const std::filesystem::path& commPath, CommRequestData& out)
		{
			std::string raw;
			if (!ReadTextFileSmall(commPath, raw))
				return false;
			picojson::value root;
			if (!picojson::parse(root, raw).empty() || !root.is<picojson::object>())
				return false;
			const auto& o = root.get<picojson::object>();
			auto getStr = [&](const char* k, const std::string& def = {}) -> std::string {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<std::string>()) ? it->second.get<std::string>() : def;
			};
			auto getInt = [&](const char* k, int32_t def) -> int32_t {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
					? static_cast<int32_t>(it->second.get<double>())
					: def;
			};
			auto getBool = [&](const char* k, bool def) -> bool {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : def;
			};

			out = {};
			out.commandId = getStr("commandId");
			out.mode = getStr("mode", "normal");
			out.output = getStr("output");
			out.height = getInt("height", 720);
			out.preset = getStr("preset");
			out.music = getBool("music", true);

			if (auto qit = o.find("queue"); qit != o.end() && qit->second.is<picojson::array>())
			{
				for (const auto& iv : qit->second.get<picojson::array>())
				{
					if (!iv.is<picojson::object>())
						continue;
					const auto& io = iv.get<picojson::object>();
					auto pit = io.find("path");
					if (pit == io.end() || !pit->second.is<std::string>() || pit->second.get<std::string>().empty())
						continue;
					CommQueueEntry e{};
					e.path = pit->second.get<std::string>();
					if (auto sit = io.find("startFrame"); sit != io.end() && sit->second.is<double>())
						e.startFrame = std::max<int32_t>(0, static_cast<int32_t>(sit->second.get<double>()));
					if (auto eit = io.find("endFrame"); eit != io.end() && eit->second.is<double>())
						e.endFrame = static_cast<int32_t>(eit->second.get<double>());
					out.queue.push_back(std::move(e));
				}
			}
			else if (const std::string singlePath = getStr("replay"); !singlePath.empty())
			{
				CommQueueEntry e{};
				e.path = singlePath;
				e.startFrame = std::max<int32_t>(0, getInt("startFrame", 0));
				e.endFrame = getInt("endFrame", -1);
				out.queue.push_back(std::move(e));
			}

			if (auto mit = o.find("marks"); mit != o.end() && mit->second.is<picojson::array>())
			{
				for (const auto& mv : mit->second.get<picojson::array>())
				{
					if (!mv.is<picojson::object>())
						continue;
					const auto& mo = mv.get<picojson::object>();
					ReplayOverlayMark m{};
					if (auto it = mo.find("startFrame"); it != mo.end() && it->second.is<double>())
						m.startFrame = static_cast<int32_t>(it->second.get<double>());
					if (auto it = mo.find("endFrame"); it != mo.end() && it->second.is<double>())
						m.endFrame = static_cast<int32_t>(it->second.get<double>());
					if (auto it = mo.find("kind"); it != mo.end() && it->second.is<std::string>())
						m.kind = it->second.get<std::string>();
					if (auto it = mo.find("label"); it != mo.end() && it->second.is<std::string>())
						m.label = it->second.get<std::string>();
					if (auto it = mo.find("path"); it != mo.end() && it->second.is<std::string>())
						m.path = it->second.get<std::string>();
					out.marks.push_back(std::move(m));
				}
			}

			if (out.commandId.empty())
			{
				// Synthesize a stable ID when launcher omitted commandId.
				out.commandId = out.mode + "|" + out.output + "|" + (out.queue.empty() ? std::string() : out.queue.front().path);
			}
			return !out.queue.empty();
		}

		void PollPlaybackOverlayFileIfDue(uint64_t nowMs)
		{
			if (nowMs - s_cliReplay.lastOverlayPollMs < 250u)
				return;
			s_cliReplay.lastOverlayPollMs = nowMs;
			const auto overlayPath = ResolvePlaybackOverlayFilePath();
			if (overlayPath.empty())
				return;
			std::string raw;
			if (!ReadTextFileSmall(overlayPath, raw))
				return;
			picojson::value root;
			if (!picojson::parse(root, raw).empty() || !root.is<picojson::object>())
				return;
			const auto& o = root.get<picojson::object>();
			std::vector<ReplayOverlayToast> parsedToasts;
			if (auto tit = o.find("toasts"); tit != o.end() && tit->second.is<picojson::array>())
			{
				for (const auto& tv : tit->second.get<picojson::array>())
				{
					if (!tv.is<picojson::object>())
						continue;
					const auto& to = tv.get<picojson::object>();
					ReplayOverlayToast t{};
					if (auto it = to.find("id"); it != to.end() && it->second.is<std::string>())
						t.id = it->second.get<std::string>();
					if (auto it = to.find("path"); it != to.end() && it->second.is<std::string>())
						t.path = it->second.get<std::string>();
					if (auto it = to.find("startFrame"); it != to.end() && it->second.is<double>())
						t.startFrame = static_cast<int32_t>(it->second.get<double>());
					if (auto it = to.find("endFrame"); it != to.end() && it->second.is<double>())
						t.endFrame = static_cast<int32_t>(it->second.get<double>());
					if (auto it = to.find("label"); it != to.end() && it->second.is<std::string>())
						t.label = it->second.get<std::string>();
					if (auto it = to.find("text"); it != to.end() && it->second.is<std::string>())
						t.text = it->second.get<std::string>();
					if (auto it = to.find("progress"); it != to.end() && it->second.is<double>())
						t.progress = std::clamp(static_cast<float>(it->second.get<double>()), 0.0f, 1.0f);
					if (auto it = to.find("state"); it != to.end() && it->second.is<std::string>())
						t.state = it->second.get<std::string>();
					if (auto it = to.find("toast"); it != to.end() && it->second.is<bool>())
						t.toast = it->second.get<bool>();
					if (auto it = to.find("folder"); it != to.end() && it->second.is<bool>())
						t.folder = it->second.get<bool>();
					parsedToasts.push_back(std::move(t));
				}
			}
			std::lock_guard lk(s_overlayBridge.mtx);
			s_overlayBridge.toasts = std::move(parsedToasts);
		}

		bool DeserializeMatchSetupJson(const std::string& json, MatchSetup& out, uint8_t& gcMaskOut,
		                               ReplayRuleOverrides* ruleOverridesOut = nullptr)
		{
			picojson::value v;
			if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(json) ||
			    !picojson::parse(v, json).empty() || !v.is<picojson::object>())
				return false;
			const auto& o = v.get<picojson::object>();
			auto safeInt = [](double raw, int lo, int hi, int fallback) noexcept -> int {
				if (!std::isfinite(raw))
					return fallback;
				if (raw < static_cast<double>(lo))
					return lo;
				if (raw > static_cast<double>(hi))
					return hi;
				return static_cast<int>(raw);
			};
			auto num = [&](const char* k, double d) {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
					? it->second.get<double>()
					: d;
			};
			auto bl = [&](const char* k, bool d) {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : d;
			};
			out = {};
			out.stageId = static_cast<uint8_t>(safeInt(num("stageId", 1.0), 0, 255, 1));
			out.stageForm = static_cast<uint8_t>(safeInt(num("stageForm", 0.0), 0, 3, 0));
			out.substageVariant = static_cast<int8_t>(safeInt(num("substageVariant", 0.0), 0, 2, 0));
			if (auto bit = o.find("bgmId"); bit != o.end() && bit->second.is<double>())
				out.bgmId = NormalizeReplayBgmIdFromJson(bit->second.get<double>(), true);
			else
				out.bgmId = 0xFFu;
			out.stockCount = static_cast<uint8_t>(safeInt(num("stockCount", 2.0), 1, 99, 2));
			out.timeMinutes = static_cast<uint8_t>(safeInt(num("timeMinutes", 6.0), 0, 99, 6));
			out.teamBattle = bl("teamBattle", false);
			out.teamAttack = bl("teamAttack", true);
			out.allowCustomMiiSize = bl("allowCustomMiiSize", false);
			out.customSpecialsEnabled = bl("customSpecialsEnabled", false);
			if (auto cit = o.find("casualS4rcHex"); cit != o.end() && cit->second.is<std::string>())
			{
				const std::string& hex = cit->second.get<std::string>();
				if (hex.size() == smash4_online::kS4rcWireBytes * 2u)
				{
					std::array<uint8_t, smash4_online::kS4rcWireBytes> s4rc{};
					HexToBytes(hex, s4rc.data(), s4rc.size());
					smash4_online::RoomCasualRules decoded{};
					if (smash4_online::decode_s4rc_trailer(s4rc.data(), s4rc.size(), decoded))
					{
						out.casual = decoded;
						out.casual.show_results = false; // Replays always skip Results screen cleanly
					}
				}
			}
			out.pauseEnabled = false;
			out.autoSkipResults = true;
			out.saltyRunback = false;
			out.rankedMode = false;
			out.competitiveTimeoutTiebreak = bl("competitiveTimeoutTiebreak", true);
			out.startNetSession = false;
			if (ruleOverridesOut)
			{
				ReplayRuleOverrides ov{};
				ov.active = true;
				ov.style = static_cast<uint8_t>(safeInt(num("style", 1.0), 0, 2, 1));
				ov.damageRatio = static_cast<uint8_t>(safeInt(num("damageRatio", 10.0), 5, 20, 10));
				ov.itemFrequency = static_cast<uint8_t>(safeInt(num("itemFrequency", 0.0), 0, 3, 0));
				ov.scoreDisplay = bl("scoreDisplay", ov.style == 0u);
				ov.damageGauge = bl("damageGauge", true);
				ov.handicapPct = static_cast<uint16_t>(safeInt(num("handicapPct", 0.0), 0, 300, 0));
				if (auto mit = o.find("itemSwitchMask"); mit != o.end() && mit->second.is<picojson::array>())
				{
					const auto& arr = mit->second.get<picojson::array>();
					for (size_t i = 0u; i < 3u && i < arr.size(); ++i)
					{
						if (arr[i].is<double>() && std::isfinite(arr[i].get<double>()))
						{
							const double dv = std::clamp(arr[i].get<double>(), 0.0, 4294967295.0);
							ov.itemSwitchMask[i] = static_cast<uint32_t>(dv);
						}
					}
				}
				*ruleOverridesOut = ov;
			}
			gcMaskOut = static_cast<uint8_t>(safeInt(num("gcSlotMask", 0.0), 0, 255, 0));
			if (auto it = o.find("matchSeed"); it != o.end() && it->second.is<std::string>())
				out.matchSeed = std::strtoull(it->second.get<std::string>().c_str(), nullptr, 10);
			if (auto it = o.find("players"); it != o.end() && it->second.is<picojson::array>())
			{
				for (const auto& pv : it->second.get<picojson::array>())
				{
					if (!pv.is<picojson::object>()) continue;
					const auto& po = pv.get<picojson::object>();
					auto pnum = [&](const char* k, double d) {
						auto pit = po.find(k);
						return (pit != po.end() && pit->second.is<double>() && std::isfinite(pit->second.get<double>()))
							? pit->second.get<double>()
							: d;
					};
					auto pbl = [&](const char* k, bool d) {
						auto pit = po.find(k);
						return (pit != po.end() && pit->second.is<bool>()) ? pit->second.get<bool>() : d;
					};
					const int slot = safeInt(pnum("slot", -1.0), -1, 7, -1);
					if (slot < 0 || slot >= 8) continue;
					auto& p = out.players[slot];
					p.active = pbl("active", false);
					p.isCpu = pbl("isCpu", false);
					p.fighterId = static_cast<uint8_t>(safeInt(pnum("fighterId", 255.0), 0, 255, 255));
					p.costumeId = static_cast<uint8_t>(safeInt(pnum("costumeId", 0.0), 0, 255, 0));
					p.teamId = static_cast<uint8_t>(safeInt(pnum("teamId", 0.0), 0, 3, 0));
					p.handicapIdx = static_cast<uint8_t>(safeInt(pnum("handicapIdx", 0.0), 0, static_cast<int>(kMaxRetailHandicapIdx), 0));
					p.cpuLevel = static_cast<uint8_t>(safeInt(pnum("cpuLevel", 0.0), 0, 9, 0));
					p.padSlot = static_cast<int8_t>(safeInt(pnum("padSlot", -1.0), -1, 16, -1));
					p.padType = static_cast<uint8_t>(safeInt(pnum("padType", 0.0), 0, 4, 0));
					if (auto pit = po.find("nametag"); pit != po.end() && pit->second.is<std::string>())
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						p.nametag = smash4_online::filter_synced_custom_nametag(
							smash4_online::sanitize_replay_display_text(pit->second.get<std::string>(), 32u));
#else
						p.nametag = pit->second.get<std::string>().substr(0, 32u);
#endif
					}
					if (auto pit = po.find("displayName"); pit != po.end() && pit->second.is<std::string>())
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						p.displayName = smash4_online::sanitize_replay_display_text(pit->second.get<std::string>(), 32u);
#else
						p.displayName = pit->second.get<std::string>().substr(0, 32u);
#endif
					}
					if (auto pit = po.find("connectCode"); pit != po.end() && pit->second.is<std::string>())
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						p.connectCode = smash4_online::sanitize_replay_display_text(pit->second.get<std::string>(), 16u);
#else
						p.connectCode = pit->second.get<std::string>().substr(0, 16u);
#endif
					}
					if (auto sit = po.find("customSpecials"); sit != po.end() && sit->second.is<picojson::array>())
					{
						const auto& sarr = sit->second.get<picojson::array>();
						for (size_t si = 0u; si < 4u && si < sarr.size(); ++si)
						{
							if (sarr[si].is<double>())
								p.customSpecials[si] = static_cast<uint8_t>(safeInt(sarr[si].get<double>(), 0, 2, 0));
						}
						p.hasCustomSpecials = true;
					}
					if (auto eit = po.find("equipment"); eit != po.end() && eit->second.is<picojson::object>())
					{
						const auto& eo = eit->second.get<picojson::object>();
						auto ein = [&](const char* k, int lo, int hi, int d) {
							auto it2 = eo.find(k);
							return (it2 != eo.end() && it2->second.is<double>())
								? safeInt(it2->second.get<double>(), lo, hi, d)
								: d;
						};
						p.equipment.attack = static_cast<int16_t>(ein("attack", -200, 200, 0));
						p.equipment.defense = static_cast<int16_t>(ein("defense", -200, 200, 0));
						p.equipment.speed = static_cast<int16_t>(ein("speed", -200, 200, 0));
						p.equipment.bonus_ids = { smash4_online::kEquipBonusNone, smash4_online::kEquipBonusNone, smash4_online::kEquipBonusNone };
						if (auto bit = eo.find("bonuses"); bit != eo.end() && bit->second.is<picojson::array>())
						{
							const auto& barr = bit->second.get<picojson::array>();
							for (size_t bi = 0u; bi < 3u && bi < barr.size(); ++bi)
							{
								if (barr[bi].is<double>())
									p.equipment.bonus_ids[bi] = static_cast<uint8_t>(safeInt(barr[bi].get<double>(), 0, 255, 255));
							}
						}
						p.equipment.canonicalize(out.casual.equip_stat_cap);
					}
					p.hasKeyConfig = pbl("hasKeyConfig", false);
					if (p.hasKeyConfig)
					{
						if (auto pit = po.find("keyConfig"); pit != po.end() && pit->second.is<std::string>())
							HexToBytes(pit->second.get<std::string>(), p.keyConfig.data(), p.keyConfig.size());
#if defined(ENABLE_4GLORY_PLUGIN)
						smash4_online::sanitize_key_config(p.keyConfig, false);
#endif
					}
#if defined(ENABLE_4GLORY_PLUGIN)
					if (auto mit = po.find("mii"); mit != po.end() && mit->second.is<picojson::object>())
					{
						const auto& mo = mit->second.get<picojson::object>();
						auto mnum = [&](const char* k, double d) {
							auto it2 = mo.find(k);
							return (it2 != mo.end() && it2->second.is<double>() && std::isfinite(it2->second.get<double>()))
								? it2->second.get<double>()
								: d;
						};
						auto mbl = [&](const char* k, bool d) {
							auto it2 = mo.find(k);
							return (it2 != mo.end() && it2->second.is<bool>()) ? it2->second.get<bool>() : d;
						};
						if (auto hit = mo.find("storeDataHex"); hit != mo.end() && hit->second.is<std::string>())
						{
							smash4_online::CustomMiiSyncRecord rec{};
							if (smash4_online::hex_to_bytes_exact(
							        hit->second.get<std::string>(),
							        rec.ffl_store_data.data(),
							        rec.ffl_store_data.size()))
							{
								const int defCls = (p.fighterId >= 1u && p.fighterId <= 3u) ? static_cast<int>(p.fighterId - 1u) : 0;
								rec.mii_class = static_cast<uint8_t>(safeInt(mnum("miiClass", static_cast<double>(defCls)), 0, 2, defCls));
								rec.voice = static_cast<uint8_t>(safeInt(mnum("voice", 0.0), 0, 4, 0));
								rec.hat_id = static_cast<uint16_t>(safeInt(mnum("hatId", 0.0), 0, 65535, 0));
								rec.outfit_id = static_cast<uint16_t>(safeInt(mnum("outfitId", 0.0), 0, 65535, 0));
								rec.fav_color = static_cast<uint8_t>(safeInt(mnum("favColor", 0.0), 0, 11, 0));
								rec.flags = mbl("customSize", false) ? smash4_online::kMiiSyncFlagCustomSize : 0u;
								if (smash4_online::extract_ffl_fav_color(rec.ffl_store_data.data()) == rec.fav_color &&
								    smash4_online::sanitize_custom_mii_sync_record(rec, out.allowCustomMiiSize))
								{
									p.hasMii = true;
									p.miiClass = rec.mii_class;
									p.miiVoice = rec.voice;
									p.miiHatId = rec.hat_id;
									p.miiOutfitId = rec.outfit_id;
									p.miiFavColor = rec.fav_color;
									p.miiCustomSize = rec.has_custom_size();
									p.miiStoreData = rec.ffl_store_data;
								}
							}
						}
						if (auto sit = mo.find("specials"); sit != mo.end() && sit->second.is<picojson::array>())
						{
							const auto& sarr = sit->second.get<picojson::array>();
							for (size_t si = 0u; si < 4u && si < sarr.size(); ++si)
							{
								if (sarr[si].is<double>())
								{
									const int v = safeInt(sarr[si].get<double>(), 0, 2, 0);
									p.customSpecials[si] = static_cast<uint8_t>(v);
								}
							}
						}
					}
#endif
				}
			}
			return true;
		}
	} // namespace

	namespace Detail
	{
		std::string SerializeMatchSetupJson(const MatchSetup& s, uint8_t gcMask, const RoomRulesConfig* roomRules)
		{
			picojson::object o;
			o["stageId"] = picojson::value(static_cast<double>(s.stageId));
			o["stageForm"] = picojson::value(static_cast<double>(s.stageForm));
			o["substageVariant"] = picojson::value(static_cast<double>(std::clamp<int8_t>(s.substageVariant, 0, 2)));
			if (s.bgmId != 0xFFu)
				o["bgmId"] = picojson::value(static_cast<double>(s.bgmId));
			o["style"] = picojson::value(static_cast<double>(roomRules ? roomRules->style : 1u));
			o["damageRatio"] = picojson::value(static_cast<double>(roomRules ? std::clamp<uint8_t>(roomRules->damageRatio, 5u, 20u) : 10u));
			o["itemFrequency"] = picojson::value(static_cast<double>(roomRules ? std::min<uint8_t>(roomRules->itemFrequency, 3u) : 0u));
			o["scoreDisplay"] = picojson::value(roomRules ? roomRules->scoreDisplay : false);
			o["damageGauge"] = picojson::value(roomRules ? roomRules->damageGauge : true);
			if (roomRules && roomRules->itemFrequency > 0u)
			{
				picojson::array maskArr;
				for (uint32_t w : roomRules->itemSwitchMask)
					maskArr.emplace_back(static_cast<double>(w));
				o["itemSwitchMask"] = picojson::value(std::move(maskArr));
			}
			o["stockCount"] = picojson::value(static_cast<double>(s.stockCount));
			o["timeMinutes"] = picojson::value(static_cast<double>(s.timeMinutes));
			o["teamBattle"] = picojson::value(s.teamBattle);
			o["teamAttack"] = picojson::value(s.teamAttack);
			o["rankedMode"] = picojson::value(s.rankedMode);
			o["competitiveTimeoutTiebreak"] = picojson::value(s.competitiveTimeoutTiebreak);
			o["allowCustomMiiSize"] = picojson::value(s.allowCustomMiiSize);
			o["customSpecialsEnabled"] = picojson::value(s.customSpecialsEnabled);
			if (s.casual.has_non_default())
			{
				std::array<uint8_t, smash4_online::kS4rcWireBytes> s4rc{};
				if (smash4_online::encode_s4rc_trailer(s.casual, s4rc))
					o["casualS4rcHex"] = picojson::value(BytesToHex(s4rc.data(), s4rc.size()));
			}
			o["gcSlotMask"] = picojson::value(static_cast<double>(gcMask));
			o["matchSeed"] = picojson::value(std::to_string(s.matchSeed));
			uint16_t maxHandicapPct = 0u;
			for (int i = 0; i < 8; ++i)
			{
				if (s.players[i].active && s.players[i].handicapIdx > 0u)
				{
#if defined(ENABLE_4GLORY_PLUGIN)
					const uint8_t clampedIdx = std::min<uint8_t>(s.players[i].handicapIdx, smash4_online::guest_layout::kMaxHandicapIdx);
					const uint16_t slotPct = smash4_online::guest_layout::handicap_damage_for_idx(clampedIdx);
#else
					const uint8_t clampedIdx = std::min<uint8_t>(s.players[i].handicapIdx, kMaxRetailHandicapIdx);
					const uint16_t slotPct = RetailHandicapDamageForIdx(clampedIdx);
#endif
					maxHandicapPct = std::max<uint16_t>(maxHandicapPct, slotPct);
				}
			}
			o["handicapPct"] = picojson::value(static_cast<double>(maxHandicapPct));
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
			{
				const auto manifest = ForGloryOnline::CoreBackend::GetActiveManifestSha256();
				o["manifestSha256"] = picojson::value(BytesToHex(manifest.data(), manifest.size()));
			}
#endif
			picojson::array parr;
			for (int i = 0; i < 8; ++i)
			{
				const auto& p = s.players[i];
				if (i >= 4 && !p.active)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(i));
				po["active"] = picojson::value(p.active);
				po["isCpu"] = picojson::value(p.isCpu);
				po["fighterId"] = picojson::value(static_cast<double>(p.fighterId));
				po["costumeId"] = picojson::value(static_cast<double>(p.costumeId));
				po["teamId"] = picojson::value(static_cast<double>(p.teamId));
				po["handicapIdx"] = picojson::value(static_cast<double>(p.handicapIdx));
				po["cpuLevel"] = picojson::value(static_cast<double>(p.cpuLevel));
				po["padSlot"] = picojson::value(static_cast<double>(p.padSlot));
				if (IsNativeKpadPadTypeU8(p.padType))
					po["padType"] = picojson::value(static_cast<double>(p.padType));
				po["nametag"] = picojson::value(p.nametag);
				if (!p.displayName.empty())
					po["displayName"] = picojson::value(p.displayName);
				if (!p.connectCode.empty())
					po["connectCode"] = picojson::value(p.connectCode);
				po["hasKeyConfig"] = picojson::value(p.hasKeyConfig);
				if (p.hasKeyConfig)
					po["keyConfig"] = picojson::value(BytesToHex(p.keyConfig.data(), p.keyConfig.size()));
				if (s.customSpecialsEnabled || p.hasCustomSpecials)
				{
					picojson::array spArr;
					for (uint8_t sp : p.customSpecials)
						spArr.emplace_back(static_cast<double>(sp <= 2u ? sp : 0u));
					po["customSpecials"] = picojson::value(std::move(spArr));
				}
				if (s.casual.equipment_mode != 0u)
				{
					const auto resolvedEq = s.casual.resolve_slot_equipment(true, p.equipment);
					if (!resolvedEq.is_neutral())
					{
						picojson::object eo;
						eo["attack"] = picojson::value(static_cast<double>(resolvedEq.attack));
						eo["defense"] = picojson::value(static_cast<double>(resolvedEq.defense));
						eo["speed"] = picojson::value(static_cast<double>(resolvedEq.speed));
						picojson::array barr;
						for (uint8_t b : resolvedEq.bonus_ids)
							barr.emplace_back(static_cast<double>(b));
						eo["bonuses"] = picojson::value(std::move(barr));
						po["equipment"] = picojson::value(std::move(eo));
					}
				}
				if (p.active && p.fighterId >= 1u && p.fighterId <= 3u)
				{
#if defined(ENABLE_4GLORY_PLUGIN)
					smash4_online::CustomMiiSyncRecord rec{};
					const uint8_t cls = static_cast<uint8_t>(p.fighterId - 1u);
					if (p.hasMii)
					{
						rec.mii_class = cls;
						rec.voice = p.miiVoice;
						rec.hat_id = p.miiHatId;
						rec.outfit_id = p.miiOutfitId;
						rec.fav_color = p.miiFavColor;
						rec.flags = p.miiCustomSize ? smash4_online::kMiiSyncFlagCustomSize : 0u;
						rec.ffl_store_data = p.miiStoreData;
						if (!smash4_online::scrub_custom_mii_sync_record_name(rec) ||
						    !smash4_online::sanitize_custom_mii_sync_record(rec, s.allowCustomMiiSize))
							(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
					}
					else
					{
						(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
					}
					picojson::object mo;
					mo["miiClass"] = picojson::value(static_cast<double>(rec.mii_class));
					mo["voice"] = picojson::value(static_cast<double>(rec.voice));
					mo["hatId"] = picojson::value(static_cast<double>(rec.hat_id));
					mo["outfitId"] = picojson::value(static_cast<double>(rec.outfit_id));
					mo["favColor"] = picojson::value(static_cast<double>(rec.fav_color));
					mo["customSize"] = picojson::value(rec.has_custom_size());
					picojson::array spArr;
					for (uint8_t sp : p.customSpecials)
						spArr.emplace_back(static_cast<double>(sp <= 2u ? sp : 0u));
					mo["specials"] = picojson::value(std::move(spArr));
					mo["storeDataHex"] = picojson::value(
						smash4_online::bytes_to_lower_hex(rec.ffl_store_data.data(), rec.ffl_store_data.size()));
					po["mii"] = picojson::value(std::move(mo));
#endif
				}
				parr.emplace_back(po);
			}
			o["players"] = picojson::value(parr);
			return picojson::value(o).serialize();
		}
	} // namespace Detail

	bool IsCliReplayModeEnabled() noexcept
	{
		if (LaunchSettings::RenderModeEnabled())
			return true;
		if (auto comm = LaunchSettings::GetReplayCommFile(); comm.has_value() && !comm->empty())
			return true;
		const auto rf = LaunchSettings::GetReplayFile();
		return rf.has_value() && !rf->empty();
	}

	ReplayOverlaySnapshot GetReplayOverlaySnapshot()
	{
		ReplayOverlaySnapshot snap{};
		const uint64_t nowMs = SteadyNowMs();
		std::lock_guard lk(s_overlayBridge.mtx);
		snap.marks = s_overlayBridge.marks;
		snap.toasts = s_overlayBridge.toasts;
		if (!s_overlayBridge.localToastText.empty() && nowMs < s_overlayBridge.localToastUntilMs)
		{
			snap.localToastText = s_overlayBridge.localToastText;
			snap.localToastActive = true;
		}
		return snap;
	}

	void NotifyReplayClipSaved(const std::string& replayPath, int32_t startFrame, int32_t endFrame)
	{
		if (replayPath.empty() || endFrame <= startFrame)
			return;
		const uint64_t nowMs = SteadyNowMs();
		{
			std::lock_guard lk(s_overlayBridge.mtx);
			bool exists = false;
			for (const auto& sc : s_overlayBridge.savedClips)
			{
				if (sc.path == replayPath && sc.startFrame == startFrame && sc.endFrame == endFrame)
				{
					exists = true;
					break;
				}
			}
			if (!exists)
				s_overlayBridge.savedClips.push_back({ replayPath, startFrame, endFrame });
			ReplayOverlayMark m{};
			m.startFrame = startFrame;
			m.endFrame = endFrame;
			m.kind = "manual";
			m.label = "Manual Clip";
			m.path = replayPath;
			s_overlayBridge.marks.push_back(std::move(m));
			s_overlayBridge.localToastText = "Clip Saved";
			s_overlayBridge.localToastUntilMs = nowMs + 2200u;
		}
		s_overlayBridge.statusDirty.store(true, std::memory_order_release);
	}

	void NotifyReplayClipRenderRequested(const std::string& replayPath,
	                                     int32_t startFrame,
	                                     int32_t endFrame,
	                                     bool music,
	                                     bool isManualClip,
	                                     const std::string& label)
	{
		if (replayPath.empty() || endFrame <= startFrame)
			return;
		if (isManualClip)
			NotifyReplayClipSaved(replayPath, startFrame, endFrame);
		const uint64_t nowMs = SteadyNowMs();
		{
			std::lock_guard lk(s_overlayBridge.mtx);
			RenderRequestOutboxEntry rr{};
			rr.seq = s_overlayBridge.nextRenderReqSeq++;
			rr.path = replayPath;
			rr.startFrame = startFrame;
			rr.endFrame = endFrame;
			rr.music = music;
			rr.clip = isManualClip;
			rr.label = label;
			s_overlayBridge.renderRequests.push_back(std::move(rr));
			s_overlayBridge.localToastText = "Rendering...";
			s_overlayBridge.localToastUntilMs = nowMs + 2600u;
		}
		s_overlayBridge.statusDirty.store(true, std::memory_order_release);
	}

	void NotifyReplayShowRender(const std::string& jobId)
	{
		if (jobId.empty())
			return;
		{
			std::lock_guard lk(s_overlayBridge.mtx);
			++s_overlayBridge.showRenderSeq;
			s_overlayBridge.showRenderId = jobId;
		}
		s_overlayBridge.statusDirty.store(true, std::memory_order_release);
	}

	BrawlOnlineCore::ReplaySessionMeta BuildReplaySessionMetaLocked(const std::string& matchId,
	                                                                uint32_t gameNumber,
	                                                                uint8_t gcSlotMask,
	                                                                bool listed)
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (auto rdir = LaunchSettings::GetReplayDir(); rdir.has_value() && !rdir->empty())
			ForGloryOnline::CoreBackend::SetReplayDirOverride(*rdir);
		ForGloryOnline::CoreBackend::SetReplayRecordingEnabledOverride(LaunchSettings::GetExplicitReplayRecordingEnabled());
#endif
		const MatchSetup& curSetup = g_activeSetup;
		std::string modeName = "unranked";
		if (curSetup.rankedMode)
			modeName = "ranked";
		else if (g_inRoomSessionMode)
			modeName = "room";
		else if (g_hasActiveHandover)
		{
			switch (g_activeHandover.mode)
			{
			case BrawlOnlineCore::SearchMode::Ranked: modeName = "ranked"; break;
			case BrawlOnlineCore::SearchMode::Unranked: modeName = curSetup.teamBattle ? "for_glory_team" : "unranked"; break;
			case BrawlOnlineCore::SearchMode::Direct: modeName = "direct"; break;
			case BrawlOnlineCore::SearchMode::Twos: modeName = "for_glory_team"; break;
			default: modeName = "unranked"; break;
			}
		}
		else if (!curSetup.startNetSession)
		{
			modeName = "offline";
		}

		uint16_t handicapPct = 0u;
		for (int s = 0; s < 8; ++s)
		{
			if (curSetup.players[s].active && curSetup.players[s].handicapIdx > 0u)
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				const uint8_t clampedIdx = std::min<uint8_t>(curSetup.players[s].handicapIdx, smash4_online::guest_layout::kMaxHandicapIdx);
				const uint16_t slotPct = smash4_online::guest_layout::handicap_damage_for_idx(clampedIdx);
#else
				const uint8_t clampedIdx = std::min<uint8_t>(curSetup.players[s].handicapIdx, kMaxRetailHandicapIdx);
				const uint16_t slotPct = RetailHandicapDamageForIdx(clampedIdx);
#endif
				handicapPct = std::max<uint16_t>(handicapPct, slotPct);
			}
		}
		if (g_inRoomSessionMode && g_roomRules.handicap && g_roomRules.handicapMaxPercent > handicapPct)
			handicapPct = std::min<uint16_t>(g_roomRules.handicapMaxPercent, 300u);

		const int localSlot = g_hasActiveHandover ? std::clamp(g_activeHandover.localSlot, 0, 7) : 0;
		const auto netHud = Rollback::GetNetHudMetrics();

		picojson::object info;
		info["matchId"] = picojson::value(matchId);
		info["game"] = picojson::value(static_cast<double>(gameNumber));
		info["mode"] = picojson::value(modeName);
		info["inRoom"] = picojson::value(g_inRoomSessionMode);
		info["ranked"] = picojson::value(curSetup.rankedMode);
		info["stageId"] = picojson::value(static_cast<double>(curSetup.stageId));
		if (curSetup.bgmId != 0xFFu)
			info["bgmId"] = picojson::value(static_cast<double>(curSetup.bgmId));
		info["stockCount"] = picojson::value(static_cast<double>(curSetup.stockCount));
		info["timeMinutes"] = picojson::value(static_cast<double>(curSetup.timeMinutes));
		info["handicapPct"] = picojson::value(static_cast<double>(handicapPct));
		info["localSlot"] = picojson::value(static_cast<double>(localSlot));
		info["localDelay"] = picojson::value(static_cast<double>(std::clamp(netHud.inputDelay, 0, 8)));
		info["isRelay"] = picojson::value(netHud.route == "relay");
		if (!g_roomRules.rulesetCode.empty())
			info["rulesetCode"] = picojson::value(g_roomRules.rulesetCode);

		BrawlOnlineCore::ReplaySessionMeta rmeta{};
		rmeta.matchId = matchId;
		rmeta.gameNumber = gameNumber;
		rmeta.infoJson = picojson::value(info).serialize();
		rmeta.setupJson = SerializeMatchSetupJson(curSetup, gcSlotMask, g_inRoomSessionMode ? &g_roomRules : nullptr);
		rmeta.listed = listed;
		return rmeta;
	}

	std::string BuildReplayEndGameJsonLocked(uint32_t lastFrame,
	                                         bool aborted,
	                                         bool peerDisconnected,
	                                         int32_t desyncFrame)
	{
		picojson::object endObj;
		endObj["aborted"] = picojson::value(aborted);
		endObj["lastFrame"] = picojson::value(static_cast<double>(lastFrame));

		const bool desynced = g_desyncDetectedInGame;
		endObj["desynced"] = picojson::value(desynced);
		endObj["peerDisconnected"] = picojson::value(peerDisconnected);
		if (desynced && desyncFrame >= 0)
			endObj["desyncFrame"] = picojson::value(static_cast<double>(desyncFrame));
		else
			endObj["desyncFrame"] = picojson::value(-1.0);

		const bool hasValidResult = g_lastMatchResult.valid &&
			(g_lastMatchResult.gameNumber == g_activeGameNumber || g_activeGameNumber == 0u);
		int winnerSlot = -1;
		if (hasValidResult && g_lastMatchResult.winnerSlot < 8u && g_lastMatchResult.numWinners > 0u)
			winnerSlot = static_cast<int>(g_lastMatchResult.winnerSlot);
		endObj["winnerSlot"] = picojson::value(static_cast<double>(winnerSlot));

		int disconnectSlot = -1;
		if (peerDisconnected && g_hasActiveHandover)
		{
			for (const auto& mp : g_activeHandover.players)
			{
				if (!mp.isLocal && mp.slot >= 0 && mp.slot < 8)
				{
					disconnectSlot = mp.slot;
					break;
				}
			}
		}
		endObj["disconnectSlot"] = picojson::value(static_cast<double>(disconnectSlot));

		// Map end method cleanly into ReplayEndMethod (1=Game, 2=Time, 3=NoContest, 4=Disconnect, 5=Desync, 6=Draw).
		std::array<bool, 8> activeSlots{};
		std::array<uint8_t, 8> teamIds{};
		std::array<uint16_t, 8> resultStocks{};
		for (size_t s = 0u; s < 8u; ++s)
		{
			activeSlots[s] = g_activeSetup.players[s].active;
			teamIds[s] = g_activeSetup.players[s].teamId;
			resultStocks[s] = hasValidResult ? g_lastMatchResult.players[s].stocks : 0u;
		}
		const int endMethod = ClassifyReplayEndMethod(
			desynced,
			peerDisconnected,
			aborted,
			hasValidResult,
			hasValidResult ? g_lastMatchResult.endReason : 0u,
			winnerSlot,
			g_activeSetup.teamBattle,
			activeSlots,
			teamIds,
			resultStocks);
		endObj["endMethod"] = picojson::value(static_cast<double>(endMethod));

		picojson::array stocksArr;
		picojson::array dmgArr;
		const bool inMelee = g_inMeleeScene.load(std::memory_order_acquire);
		for (int s = 0; s < 8; ++s)
		{
			int stVal = 255;
			int dmgVal = 65535;
			if (g_activeSetup.players[s].active)
			{
				if (hasValidResult)
				{
					stVal = static_cast<int>(std::min<uint16_t>(g_lastMatchResult.players[s].stocks, 99u));
					if (g_lastMatchResult.players[s].damagePercent <= 999u)
						dmgVal = static_cast<int>(g_lastMatchResult.players[s].damagePercent);
				}
				if (stVal == 255 && inMelee)
				{
					const uint32_t portBase = wiiunet::smash4::kMatchResultPortsBase +
						static_cast<uint32_t>(s) * wiiunet::smash4::kMatchResultPortStride;
					if (memory_isAddressRangeAccessible(portBase + wiiunet::smash4::kMatchResultStocksOff, 1u))
					{
						const int8_t liveSt = static_cast<int8_t>(ReadU8(portBase + wiiunet::smash4::kMatchResultStocksOff));
						if (liveSt >= 0 && liveSt <= 99)
							stVal = static_cast<int>(liveSt);
					}
				}
				if (inMelee &&
				    (dmgVal == 65535 || stVal == 255 || stVal == 0) &&
				    memory_isAddressRangeAccessible(wiiunet::smash4::kFighterManagerPtrAddr, 4u))
				{
					const uint32_t fmPtr = ReadBE32(wiiunet::smash4::kFighterManagerPtrAddr);
					const uint32_t entryOff = wiiunet::smash4::kFmEntriesOff + static_cast<uint32_t>(s) * 4u;
					if (wiiunet::smash4::valid_mem2_ptr(fmPtr) &&
					    memory_isAddressRangeAccessible(fmPtr + entryOff, 4u))
					{
						const uint32_t entryPtr = ReadBE32(fmPtr + entryOff);
						if (wiiunet::smash4::valid_mem2_ptr(entryPtr))
						{
							if ((stVal == 255 || (!hasValidResult && stVal == 0)) &&
							    memory_isAddressRangeAccessible(entryPtr + 0xC4u, 4u))
							{
								const uint32_t entryStocks = ReadBE32(entryPtr + 0xC4u);
								if (entryStocks <= 99u && (stVal == 255 || entryStocks > 0u))
									stVal = static_cast<int>(entryStocks);
							}
							if (dmgVal == 65535 &&
							    memory_isAddressRangeAccessible(entryPtr + wiiunet::smash4::kEntryDamageOff, 4u))
							{
								const uint32_t dmgBits = ReadBE32(entryPtr + wiiunet::smash4::kEntryDamageOff);
								float dmg = 0.0f;
								std::memcpy(&dmg, &dmgBits, sizeof(dmg));
								if (std::isfinite(dmg) && dmg >= 0.0f && dmg <= 999.9f)
									dmgVal = std::clamp<int>(static_cast<int>(std::lround(dmg)), 0, 999);
							}
						}
					}
				}
			}
			stocksArr.emplace_back(static_cast<double>(stVal));
			dmgArr.emplace_back(static_cast<double>(dmgVal));
		}
		endObj["stocksRemaining"] = picojson::value(std::move(stocksArr));
		endObj["damagePercent"] = picojson::value(std::move(dmgArr));
		return picojson::value(endObj).serialize();
	}

	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[8], const GameCube::PadStatus gcInputs[8],
	                            uint32_t checksum)
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return;
		BrawlOnlineCore::ReplayFrameRecord rec{};
		rec.frame = frame;
		rec.portsMask = activeSlotMask;
		rec.checksum = checksum;
		for (int s = 0; s < 8; ++s)
		{
			if (activeSlotMask & (1u << s))
				PackPadSlot(rec.padSlots[s].data(), (gcSlotMask & (1u << s)) != 0u, inputs[s], gcInputs[s]);
		}
		BrawlOnlineCore::ReplayRecordFrame(rec);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			smash4_online::ReplayFighterTelemetryFrame tf{};
			if (LookupFighterTelemetryForFrame(static_cast<int32_t>(frame), tf))
				ForGloryOnline::CoreBackend::ReplayRecordFighterTelemetry(tf);
		}
#endif
	}

	namespace
	{
		std::atomic<uint32_t> g_activeReplaySimVersion{ 0u };
		std::atomic<uint32_t> g_activeReplayFormatVersion{ 0u };

		void TickReplayHostBridge();

		bool LaunchReplayInternal(const std::string& path,
		                          bool isCliReplay,
		                          int32_t startFrame,
		                          int32_t endFrame,
		                          bool exitOnEnd,
		                          bool renderMode,
		                          std::string& errOut)
		{
			try
			{
			if (!g_eligible.load(std::memory_order_acquire) || !Rollback::HasBaseSnapshot())
			{
				errOut = "BaseSnapshot not ready for replay playback";
				return false;
			}

			MatchSetup setup{};
			ReplayRuleOverrides replayRules{};
			uint8_t portsMask = 0u;
			uint8_t gcMask = 0u;
			uint32_t replaySimVersion = 0u;
			uint32_t replayFormatVersion = 0u;
			std::vector<Rollback::ReplayPlaybackFrame> playFrames;
			Rollback::ReplayPlaybackOptions opts{};
			opts.replayPath = path;
			opts.startFrame = std::max<int32_t>(0, startFrame);
			opts.endFrame = endFrame;
			opts.exitOnEnd = exitOnEnd;
			opts.isCliReplay = isCliReplay;
			opts.renderMode = renderMode;

#if defined(ENABLE_4GLORY_PLUGIN)
			smash4_online::ParsedSm4Rep parsed{};
			if (ForGloryOnline::CoreBackend::ReplayLoadParsed(path, parsed, errOut))
			{
				if (parsed.frames.empty())
				{
					errOut = "Replay contains zero frames";
					return false;
				}
				replaySimVersion = parsed.meta.sim_version;
				replayFormatVersion = (parsed.meta.format_version != 0u) ? parsed.meta.format_version : parsed.version;
				replayRules = ResolveReplayRuleOverridesFromMeta(
					parsed.meta.has_match_setup,
					parsed.meta.match_setup.stock_count,
					parsed.meta.match_setup.launch_rate_x10,
					parsed.meta.match_setup.ruleset_bits,
					parsed.meta.flags,
					parsed.meta.handicap_pct);
				const uint8_t numPlayers = std::clamp<uint8_t>(
					parsed.meta.num_players, 1u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
				portsMask = (parsed.meta.has_match_setup && parsed.meta.match_setup.active_player_mask != 0u)
					? parsed.meta.match_setup.active_player_mask
					: static_cast<uint8_t>((1u << numPlayers) - 1u);

				if (parsed.meta.has_match_setup)
				{
					for (const auto& mp : parsed.meta.match_setup.players)
					{
						if (mp.slot < 8u && mp.pad_type == smash4_online::PadType::kGcc)
							gcMask |= static_cast<uint8_t>(1u << mp.slot);
					}
				}
				else
				{
					gcMask = portsMask;
				}

				setup = {};
				setup.stageId = static_cast<uint8_t>(parsed.meta.has_match_setup
					? parsed.meta.match_setup.stage_id
					: ((parsed.meta.stage_id != smash4_online::kReplayUnknownStage) ? parsed.meta.stage_id : 1u));
				setup.stageForm = parsed.meta.has_match_setup ? parsed.meta.match_setup.stage_form : 0u;
				setup.bgmId = 0xFFu;
				setup.stockCount = (parsed.meta.has_match_setup && parsed.meta.match_setup.stock_count > 0u)
					? parsed.meta.match_setup.stock_count
					: 2u;
				setup.timeMinutes = parsed.meta.has_match_setup
					? static_cast<uint8_t>(parsed.meta.match_setup.time_seconds / 60u)
					: 6u;
				setup.teamBattle = parsed.meta.has_match_setup
					? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleTeamsOn) != 0u)
					: ((parsed.meta.flags & smash4_online::kReplayFlagTeams) != 0u);
				setup.teamAttack = parsed.meta.has_match_setup
					? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleTeamAttack) != 0u)
					: true;
				setup.allowCustomMiiSize = parsed.meta.has_match_setup
					? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleCustomMiiSize) != 0u)
					: false;
				setup.customSpecialsEnabled = parsed.meta.has_match_setup
					? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleCustomsOn) != 0u)
					: false;
				setup.pauseEnabled = false;
				setup.autoSkipResults = true;
				setup.saltyRunback = false;
				setup.rankedMode = false;
				setup.startNetSession = false;
				setup.matchSeed = (parsed.meta.match_seed != 0ull)
					? parsed.meta.match_seed
					: (parsed.meta.has_match_setup ? parsed.meta.match_setup.match_seed : 0x534D345355533330ULL);

				const bool headerHadHandicapPct = (replayRules.handicapPct > 0u);
				const bool allowModKc = smash4_online::is_non_zero_manifest(parsed.meta.manifest_sha256) &&
					!smash4_online::is_canonical_vanilla_manifest(parsed.meta.manifest_sha256);

				for (uint8_t s = 0u; s < 8u; ++s)
				{
					if ((portsMask & (1u << s)) == 0u)
						continue;
					auto& p = setup.players[s];
					p.active = true;
					p.fighterId = 4u;
					p.costumeId = 0u;
					p.teamId = 0u;
					const bool isGc = (gcMask & (1u << s)) != 0u;
					p.padSlot = static_cast<int8_t>(isGc ? (9 + s) : s);

					if (parsed.meta.has_match_setup)
					{
						for (const auto& mp : parsed.meta.match_setup.players)
						{
							if (mp.slot == s)
							{
								p.fighterId = static_cast<uint8_t>(mp.fighter_id & 0xFFu);
								p.costumeId = mp.costume_id;
								p.teamId = (mp.team_id == smash4_online::kMatchTeamNone) ? 0u : mp.team_id;
								p.padType = smash4_online::is_native_kpad_pad_type(mp.pad_type)
									? static_cast<uint8_t>(mp.pad_type)
									: 0u;
								if (mp.name_len > 0u)
								{
									p.nametag = smash4_online::filter_synced_custom_nametag(
										smash4_online::decode_nametag_utf16be(mp.nametag_utf16be, mp.name_len));
								}
								if (mp.has_s4cp)
								{
									p.hasKeyConfig = true;
									p.keyConfig = mp.key_config;
									smash4_online::sanitize_key_config(p.keyConfig, allowModKc);
								}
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
						if (p.fighterId == 4u && matchedRpm->fighter_id != smash4_online::kReplayUnknownFighter)
							p.fighterId = static_cast<uint8_t>(matchedRpm->fighter_id & 0xFFu);
						if (p.costumeId == 0u && matchedRpm->costume_id != smash4_online::kReplayUnknownCostume)
							p.costumeId = matchedRpm->costume_id;
						if (matchedRpm->team_id != smash4_online::kReplayNoTeam)
							p.teamId = matchedRpm->team_id;
						p.isCpu = ((matchedRpm->player_flags & smash4_online::kReplayPlayerFlagCpu) != 0u);
						const uint8_t unpackedHcIdx = UnpackReplayPlayerHandicapIdx(matchedRpm->player_flags);
						if (unpackedHcIdx > 0u)
						{
							const uint16_t slotDmg = smash4_online::guest_layout::handicap_damage_for_idx(unpackedHcIdx);
							if (!headerHadHandicapPct && slotDmg > replayRules.handicapPct)
								replayRules.handicapPct = slotDmg;
							p.handicapIdx = smash4_online::guest_layout::clamp_handicap_idx(
								unpackedHcIdx, replayRules.handicapPct);
						}
						p.displayName = smash4_online::sanitize_replay_display_text(matchedRpm->display_name, 32u);
						p.connectCode = smash4_online::sanitize_replay_display_text(matchedRpm->connect_code, 16u);
						if (p.nametag.empty() && !p.displayName.empty())
							p.nametag = smash4_online::filter_synced_custom_nametag(p.displayName);
					}

					// Inject embedded S4MT Mii Fighter record + specials if present.
					for (const auto& sme : parsed.meta.mii_entries)
					{
						if (sme.slot == s)
						{
							smash4_online::CustomMiiSyncRecord rec = sme.record;
							if (smash4_online::scrub_custom_mii_sync_record_name(rec) &&
							    smash4_online::sanitize_custom_mii_sync_record(rec, setup.allowCustomMiiSize))
							{
								p.hasMii = true;
								p.miiClass = rec.mii_class;
								p.miiVoice = rec.voice;
								p.miiHatId = rec.hat_id;
								p.miiOutfitId = rec.outfit_id;
								p.miiFavColor = rec.fav_color;
								p.miiCustomSize = rec.has_custom_size();
								p.miiStoreData = rec.ffl_store_data;
								for (size_t si = 0; si < 4u; ++si)
									p.customSpecials[si] = (sme.specials[si] <= 2u) ? sme.specials[si] : 0u;
							}
							break;
						}
					}
				}
				CanonicalizeHumanPadSlotsForMatch(setup, /*isForGloryMode=*/false, gcMask);

				opts.netplayMode = static_cast<uint8_t>(parsed.meta.netplay_mode);
				opts.modLabel = parsed.meta.mod_label;
				opts.syncDigests.reserve(parsed.meta.sync_digests.size());
				for (const auto& sd : parsed.meta.sync_digests)
					opts.syncDigests.push_back(Rollback::ReplaySyncDigestPoint{ sd.frame_index, sd.gameplay_crc32, sd.state_xxh64 });

				std::array<uint8_t, Rollback::kMaxReplaySlots> denseToPhys{};
				uint8_t denseCount = 0u;
				for (uint8_t phys = 0u; phys < Rollback::kMaxReplaySlots; ++phys)
				{
					if ((portsMask & (1u << phys)) != 0u)
						denseToPhys[denseCount++] = phys;
				}

				playFrames.reserve(parsed.frames.size());
				for (const auto& fr : parsed.frames)
				{
					Rollback::ReplayPlaybackFrame pf{};
					pf.frame = static_cast<uint32_t>(std::max<int32_t>(0, fr.frame_index));
					pf.portsMask = portsMask;
					pf.checksum = fr.gameplay_crc32;
					for (uint8_t d = 0u; d < denseCount && d < numPlayers; ++d)
					{
						const uint8_t phys = denseToPhys[d];
						const auto& pad = fr.slots[d].pad;
						if ((gcMask & (1u << phys)) != 0u)
						{
							auto& gc = pf.gcInputs[phys];
							gc = GameCube::PadStatus::Neutral();
							gc.buttons = pad.buttons;
							gc.stickX = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sx), 0, 255));
							gc.stickY = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sy), 0, 255));
							gc.cStickX = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cx), 0, 255));
							gc.cStickY = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cy), 0, 255));
							gc.triggerL = pad.tl;
							gc.triggerR = pad.tr;
						}
						else if (IsNativeKpadPadTypeU8(setup.players[phys].padType))
						{
							auto& vp = pf.inputs[phys];
							vp = {};
							const auto pt = static_cast<smash4_online::PadType>(setup.players[phys].padType);
							smash4_online::Smash4Kpad kpad = smash4_online::replay_pad_to_smash4_kpad(pad);
							smash4_online::canonicalize_smash4_kpad(kpad, pt);
							vp.hasRawKpad = true;
							vp.kpadDevType = smash4_online::kpad_dev_type_for_pad_type(pt);
							vp.kpadHold = kpad.wpad_hold;
							vp.kpadFsStickX = smash4_online::dequantize_kpad_fs_stick(kpad.fs_sx);
							vp.kpadFsStickY = smash4_online::dequantize_kpad_fs_stick(kpad.fs_sy);
							vp.kpadAccSpeed = smash4_online::dequantize_kpad_acc_speed(kpad.acc_speed_q8);
							vp.kpadAccX = smash4_online::dequantize_kpad_acc_axis(kpad.acc_x_q7);
							vp.kpadAccY = smash4_online::dequantize_kpad_acc_axis(kpad.acc_y_q7);
							vp.kpadAccVertX = smash4_online::dequantize_kpad_acc_vert_x(kpad.acc_vert_x_q7);
							vp.lx = vp.kpadFsStickX;
							vp.ly = vp.kpadFsStickY;
						}
						else
						{
							auto& vp = pf.inputs[phys];
							vp = {};
							vp.buttons = MapSmash4HpadToVpad(pad.buttons);
							vp.lx = std::clamp(static_cast<float>(pad.sx) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
							vp.ly = std::clamp(static_cast<float>(pad.sy) / static_cast<float>(wiiunet::smash4::kStickMax), -1.0f, 1.0f);
							vp.rx = std::clamp(static_cast<float>(pad.cx) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
							vp.ry = std::clamp(static_cast<float>(pad.cy) / static_cast<float>(wiiunet::smash4::kSubstickMax), -1.0f, 1.0f);
							vp.triggerL = std::clamp(static_cast<float>(pad.tl) / static_cast<float>(wiiunet::smash4::kTriggerMax), 0.0f, 1.0f);
							vp.triggerR = std::clamp(static_cast<float>(pad.tr) / static_cast<float>(wiiunet::smash4::kTriggerMax), 0.0f, 1.0f);
						}
					}
					playFrames.push_back(std::move(pf));
				}
			}
			else
#endif
			{
				BrawlOnlineCore::LoadedReplay loaded{};
				if (!BrawlOnlineCore::ReplayLoadForPlayback(path, loaded, errOut))
					return false;
				if (loaded.frames.empty())
				{
					errOut = "Replay contains zero frames";
					return false;
				}
				if (!DeserializeMatchSetupJson(loaded.setupJson, setup, gcMask, &replayRules))
				{
					errOut = "Failed to parse replay SETP JSON";
					return false;
				}
				portsMask = loaded.portsMask;
				playFrames.reserve(loaded.frames.size());
				for (const auto& r : loaded.frames)
				{
					Rollback::ReplayPlaybackFrame pf{};
					pf.frame = r.frame;
					pf.portsMask = r.portsMask;
					pf.checksum = r.checksum;
					for (size_t s = 0; s < Rollback::kMaxReplaySlots; ++s)
					{
						bool isGc = false;
						UnpackPadSlot(r.padSlots[s].data(), isGc, pf.inputs[s], pf.gcInputs[s]);
					}
					playFrames.push_back(std::move(pf));
				}
			}

			if (ShouldBlockPlaybackForUnownedDlcStage(setup.stageId, GetLocalUnownedDlcStageMask()))
			{
				errOut = "This replay is on a DLC stage. Add your Smash 4 USA DLC folder in Settings to watch DLC-stage replays.";
				cemuLog_log(LogType::Force,
					"[Smash4Replay] Blocked replay '{}' on unowned DLC stage {} (unownedMask=0x{:02x})",
					path, static_cast<unsigned>(setup.stageId),
					static_cast<unsigned>(GetLocalUnownedDlcStageMask()));
				return false;
			}

			{
				std::lock_guard lk(g_mtx);
				g_replayRuleOverrides = replayRules;
			}
			g_activeReplaySimVersion.store(replaySimVersion, std::memory_order_release);
			g_activeReplayFormatVersion.store(replayFormatVersion, std::memory_order_release);
			g_gcSlotMask.store(gcMask, std::memory_order_release);
			PublishRollbackSlotPadTypesFromSetup(setup);
			const uint32_t totalFrames = static_cast<uint32_t>(playFrames.size());
			const size_t digestCount = opts.syncDigests.size();
			const bool wasAlreadyInReplay = Rollback::IsReplayPlaybackActive();
			Rollback::RegisterReplayHostTickCallback(&TickReplayHostBridge);
			Rollback::SetReplayPlayback(true, portsMask, gcMask, std::move(playFrames), std::move(opts));
			cemuLog_log(LogType::Force,
				"[Smash4Replay] Starting playback of '{}' (frames={}, digests={}, fmtVer={}, simVer={}, style={}, dmgRatio={}, items={}, hcPct={}, stage={}, seed=0x{:016x}, ports=0x{:x}, gcMask=0x{:x}, start={}, end={}, exitOnEnd={})",
				path, totalFrames, digestCount, replayFormatVersion, replaySimVersion,
				static_cast<unsigned>(replayRules.style), static_cast<unsigned>(replayRules.damageRatio),
				static_cast<unsigned>(replayRules.itemFrequency), static_cast<unsigned>(replayRules.handicapPct),
				setup.stageId, setup.matchSeed,
				portsMask, gcMask, startFrame, endFrame, exitOnEnd ? 1 : 0);
			if (!RequestMatchLaunch(setup))
			{
				Rollback::SetReplayPlayback(false, 0u, 0u, {}, {});
				ResetActiveReplaySimVersion();
				g_gcSlotMask.store(0u, std::memory_order_release);
				if (errOut.empty())
					errOut = "Failed to queue replay match launch";
				return false;
			}
			if (wasAlreadyInReplay)
				Rollback::RequestReplayMatchSwitch();
			s_cliReplay.currentReplayPath = path;
			if (isCliReplay)
			{
				WritePlaybackStatusJsonAtomic(
					startFrame > 0 ? "seeking" : "loading",
					path, 0, totalFrames, false, 1.0f, 0u, {}, startFrame, endFrame, 0);
				s_cliReplay.lastStatusState = startFrame > 0 ? "seeking" : "loading";
				s_cliReplay.lastStatusWriteMs = SteadyNowMs();
			}
			return true;
			}
			catch (const std::exception& e)
			{
				Rollback::SetReplayPlayback(false, 0u, 0u, {}, {});
				ResetActiveReplaySimVersion();
				g_gcSlotMask.store(0u, std::memory_order_release);
				errOut = std::string("Replay launch failed: ") + e.what();
				cemuLog_log(LogType::Force, "[Smash4Replay] LaunchReplayInternal exception for '{}': {}", path, e.what());
				return false;
			}
			catch (...)
			{
				Rollback::SetReplayPlayback(false, 0u, 0u, {}, {});
				ResetActiveReplaySimVersion();
				g_gcSlotMask.store(0u, std::memory_order_release);
				errOut = "Replay launch failed (unknown exception)";
				cemuLog_log(LogType::Force, "[Smash4Replay] LaunchReplayInternal unknown exception for '{}'", path);
				return false;
			}
		}
	} // namespace

	uint32_t GetActiveReplaySimVersion() noexcept
	{
		if (!Rollback::IsReplayPlaybackActive())
			return 0u;
		return g_activeReplaySimVersion.load(std::memory_order_acquire);
	}

	uint32_t GetActiveReplayFormatVersion() noexcept
	{
		if (!Rollback::IsReplayPlaybackActive())
			return 0u;
		return g_activeReplayFormatVersion.load(std::memory_order_acquire);
	}

	void ResetActiveReplaySimVersion() noexcept
	{
		g_activeReplaySimVersion.store(0u, std::memory_order_release);
		g_activeReplayFormatVersion.store(0u, std::memory_order_release);
		std::lock_guard lk(g_mtx);
		g_replayRuleOverrides = {};
	}

	bool StartReplayPlayback(const std::string& path, std::string& errOut)
	{
		return LaunchReplayInternal(path, /*isCliReplay=*/false, 0, -1, /*exitOnEnd=*/false, /*renderMode=*/false, errOut);
	}

	namespace
	{
		double EstimateCommRenderDurationSec(const std::vector<CommQueueEntry>& queue)
		{
			double totalFrames = 0.0;
			for (const auto& item : queue)
			{
				if (item.endFrame > item.startFrame)
				{
					totalFrames += static_cast<double>(item.endFrame - item.startFrame);
				}
				else
				{
					totalFrames += 1800.0; // Conservative 30s fallback when endFrame is open
				}
			}
			return std::max(1.0, totalFrames / 60.0);
		}

		bool ExecuteCommRequest(const CommRequestData& req, bool isCommDriven, std::string& errOut)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (s_cliReplay.activeRenderOpen)
			{
				(void)smash4_online::global_clip_recorder().close(true);
				s_cliReplay.activeRenderOpen = false;
			}
			ForGloryOnline::Extensions::SetMuteMusicEnabled(!req.music);
#endif
			s_cliReplay.activeCommandId = req.commandId;
			s_cliReplay.activeMode = req.mode;
			s_cliReplay.activeOutput = req.output;
			s_cliReplay.queue = req.queue;
			s_cliReplay.queueIndex = 0u;
			s_cliReplay.renderedCount = 0u;
			s_cliReplay.isCommDriven = isCommDriven;
			s_cliReplay.commIdleWaiting = false;

			{
				std::lock_guard lk(s_overlayBridge.mtx);
				s_overlayBridge.marks = req.marks;
			}

			const bool isRender = (req.mode == "render");
#if defined(ENABLE_4GLORY_PLUGIN)
			if (isRender)
			{
				if (req.output.empty())
				{
					errOut = "Render request is missing output MP4 path";
					return false;
				}
				const auto spec = smash4_online::parse_clip_preset(req.preset, req.height);
				smash4_online::ClipRecorderOpenOptions openOpts{};
				openOpts.height = spec.height;
				openOpts.size_preset = spec.size_preset;
				openOpts.estimated_duration_sec = EstimateCommRenderDurationSec(req.queue);
				openOpts.fps_num = 60;
				openOpts.fps_den = 1;
				openOpts.audio_rate = smash4_online::kClipDefaultAudioRate;
				openOpts.allow_hardware = true;

				if (auto openErr = smash4_online::global_clip_recorder().open(req.output, openOpts))
				{
					errOut = *openErr;
					return false;
				}
				s_cliReplay.activeRenderOpen = true;
				cemuLog_log(LogType::Force,
					"[Smash4Replay] Render opened '{}' ({}p, preset='{}', clips={}, estSec={:.1f}, backend='{}')",
					req.output, spec.height, req.preset.empty() ? "auto" : req.preset,
					req.queue.size(), openOpts.estimated_duration_sec,
					smash4_online::global_clip_recorder().backend_name());
			}
#else
			if (isRender)
			{
				errOut = "Video rendering requires ENABLE_4GLORY_PLUGIN";
				return false;
			}
#endif
			const auto& first = req.queue.front();
			const bool exitOnEnd = (!isRender && !isCommDriven && LaunchSettings::ReplayExitOnEndEnabled());
			const bool ok = LaunchReplayInternal(
				first.path, /*isCliReplay=*/true, first.startFrame, first.endFrame, exitOnEnd, isRender, errOut);
			if (!ok && s_cliReplay.activeRenderOpen)
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				(void)smash4_online::global_clip_recorder().close(true);
#endif
				s_cliReplay.activeRenderOpen = false;
			}
			return ok;
		}
	} // namespace

	bool StartReplayPlaybackFromLaunchSettings(std::string* errOut)
	{
		try
		{
			if (const auto commPath = ResolveReplayCommFilePath(); !commPath.empty())
			{
				CommRequestData req{};
				if (!ParseReplayCommFile(commPath, req))
				{
					s_cliReplay.isCommDriven = true;
					s_cliReplay.commIdleWaiting = true;
					WritePlaybackStatusJsonAtomic("idle", {}, 0, 0u, false, 1.0f, 0u);
					s_cliReplay.lastStatusState = "idle";
					s_cliReplay.lastStatusWriteMs = SteadyNowMs();
					return true;
				}
				std::string err;
				const bool ok = ExecuteCommRequest(req, /*isCommDriven=*/true, err);
				if (!ok)
				{
					cemuLog_log(LogType::Force, "[Smash4Replay] Comm request '{}' failed: {}", req.commandId, err);
					WritePlaybackStatusJsonAtomic("error", req.queue.empty() ? std::string() : req.queue.front().path, 0, 0u, false, 1.0f, 0u, err);
					s_cliReplay.commIdleWaiting = true;
					if (errOut) *errOut = err;
				}
				return ok;
			}

			const auto rf = LaunchSettings::GetReplayFile();
			if (!rf.has_value() || rf->empty())
			{
				if (errOut) *errOut = "No --replay file configured";
				return false;
			}
			std::string pathUtf8;
			try
			{
				const auto u8Path = rf->u8string();
				pathUtf8.assign(reinterpret_cast<const char*>(u8Path.data()), u8Path.size());
			}
			catch (const std::exception& e)
			{
				const std::string err = std::string("Invalid replay path encoding: ") + e.what();
				cemuLog_log(LogType::Force, "[Smash4Replay] {}", err);
				WritePlaybackStatusJsonAtomic("error", {}, 0, 0u, false, 1.0f, 0u, err);
				if (errOut) *errOut = err;
				return false;
			}
			const int32_t startFrame = LaunchSettings::GetReplayStartFrame().has_value()
				? static_cast<int32_t>(*LaunchSettings::GetReplayStartFrame())
				: 0;
			const int32_t endFrame = LaunchSettings::GetReplayEndFrame().has_value()
				? static_cast<int32_t>(*LaunchSettings::GetReplayEndFrame())
				: -1;

			if (LaunchSettings::RenderModeEnabled())
			{
				const auto outPathOpt = LaunchSettings::GetRenderOutputPath();
				if (!outPathOpt.has_value() || outPathOpt->empty())
				{
					const std::string err = "Headless --render requires --render-out <path.mp4> or --replay-comm <path.json>";
					cemuLog_log(LogType::Force, "[Smash4Replay] {}", err);
					WritePlaybackStatusJsonAtomic("error", pathUtf8, 0, 0u, false, 1.0f, 0u, err);
					if (errOut) *errOut = err;
					return false;
				}
				const auto u8Out = outPathOpt->u8string();
				CommRequestData req{};
				req.commandId = "cli-render";
				req.mode = "render";
				req.output.assign(reinterpret_cast<const char*>(u8Out.data()), u8Out.size());
				req.preset = LaunchSettings::GetRenderPreset().value_or("720p");
				req.height = 720;
				const char* envMusicOff = std::getenv("FORGLORY_MUSIC_OFF");
				req.music = !(envMusicOff && envMusicOff[0] && envMusicOff[0] != '0');
				req.queue.push_back({ pathUtf8, startFrame, endFrame });
				std::string err;
				const bool ok = ExecuteCommRequest(req, /*isCommDriven=*/false, err);
				if (!ok)
				{
					cemuLog_log(LogType::Force, "[Smash4Replay] CLI --render launch failed: {}", err);
					WritePlaybackStatusJsonAtomic("error", pathUtf8, 0, 0u, false, 1.0f, 0u, err);
					if (errOut) *errOut = err;
				}
				return ok;
			}

			const bool exitOnEnd = LaunchSettings::ReplayExitOnEndEnabled();
			std::string err;
			const bool ok = LaunchReplayInternal(pathUtf8, /*isCliReplay=*/true, startFrame, endFrame, exitOnEnd, /*renderMode=*/false, err);
			if (!ok)
			{
				cemuLog_log(LogType::Force, "[Smash4Replay] Failed to launch CLI replay '{}': {}", pathUtf8, err);
				WritePlaybackStatusJsonAtomic("error", pathUtf8, 0, 0u, false, 1.0f, 0u, err);
				if (errOut) *errOut = err;
			}
			return ok;
		}
		catch (const std::exception& e)
		{
			const std::string err = std::string("Replay launch exception: ") + e.what();
			cemuLog_log(LogType::Force, "[Smash4Replay] {}", err);
			WritePlaybackStatusJsonAtomic("error", {}, 0, 0u, false, 1.0f, 0u, err);
			if (errOut) *errOut = err;
			return false;
		}
		catch (...)
		{
			const std::string err = "Replay launch exception (unknown)";
			cemuLog_log(LogType::Force, "[Smash4Replay] {}", err);
			WritePlaybackStatusJsonAtomic("error", {}, 0, 0u, false, 1.0f, 0u, err);
			if (errOut) *errOut = err;
			return false;
		}
	}

	void Detail::DispatchPlaybackColdBootToCss(const char* curtainLabel) noexcept
	{
		if (curtainLabel && curtainLabel[0])
			ArmBootJoinCurtain(curtainLabel);
		SaveOfflineRulesIfNeeded();
		WriteBE32(kVaGlobalModeId, 0x01u);
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssSession = true;
			g_onCssLive = false;
			g_cssAutoJoinedThisEntry = false;
			g_cssUpdateFrame = 0;
			g_inRoomSessionMode = false;
			g_returningFromRoomMatch = false;
			g_codePrompt = CodePromptKind::None;
		}
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
	}

	namespace
	{
		void TickReplayHostBridge()
		{
			// 3. Poll `<comm>.overlay.json` (in-game render toasts) and `<comm>` (new launcher commands).
			const uint64_t nowMs = SteadyNowMs();
			PollPlaybackOverlayFileIfDue(nowMs);

			if (const auto commPath = ResolveReplayCommFilePath(); !commPath.empty() && (nowMs - s_cliReplay.lastCommPollMs) >= 200u)
			{
				s_cliReplay.lastCommPollMs = nowMs;
				CommRequestData nextReq{};
				if (ParseReplayCommFile(commPath, nextReq) && nextReq.commandId != s_cliReplay.activeCommandId)
				{
					std::string err;
					if (!ExecuteCommRequest(nextReq, /*isCommDriven=*/true, err))
					{
						cemuLog_log(LogType::Force, "[Smash4Replay] Hot-reload comm '{}' failed: {}", nextReq.commandId, err);
						WritePlaybackStatusJsonAtomic("error", nextReq.queue.empty() ? std::string() : nextReq.queue.front().path, 0, 0u, false, 1.0f, 0u, err);
						s_cliReplay.lastStatusState = "error";
						s_cliReplay.lastStatusWriteMs = nowMs;
					}
					return;
				}
			}

			// 4. Advance headless render queue segments and finalize MP4 atomically when done.
			const auto hud = Rollback::GetReplayPlaybackHudState();
			if (s_cliReplay.activeRenderOpen && hud.renderSegmentDone)
			{
				++s_cliReplay.renderedCount;
				if (s_cliReplay.queueIndex + 1u < s_cliReplay.queue.size())
				{
					++s_cliReplay.queueIndex;
					const auto& nextItem = s_cliReplay.queue[s_cliReplay.queueIndex];
					if (nextItem.path == s_cliReplay.currentReplayPath)
					{
						Rollback::ReplayControlStartRenderSegment(nextItem.startFrame, nextItem.endFrame);
					}
					else
					{
						std::string err;
						if (!LaunchReplayInternal(nextItem.path, /*isCliReplay=*/true, nextItem.startFrame, nextItem.endFrame,
						                          /*exitOnEnd=*/false, /*renderMode=*/true, err))
						{
#if defined(ENABLE_4GLORY_PLUGIN)
							(void)smash4_online::global_clip_recorder().close(true);
#endif
							s_cliReplay.activeRenderOpen = false;
							WritePlaybackStatusJsonAtomic("error", nextItem.path, 0, 0u, false, 1.0f, 0u, err);
							if (!s_cliReplay.isCommDriven)
							{
								TCL::Rollback_WaitGpuIdle(true);
								cemuLog_waitForFlush();
								std::_Exit(1);
							}
						}
					}
					return;
				}

				// Final clip rendered: close MP4 atomically (<output>.part -> <output>).
				std::optional<std::string> closeErr;
				uint64_t writtenFrames = 0u;
#if defined(ENABLE_4GLORY_PLUGIN)
				writtenFrames = smash4_online::global_clip_recorder().frames_written();
				closeErr = smash4_online::global_clip_recorder().close(false);
#endif
				s_cliReplay.activeRenderOpen = false;
				if (closeErr.has_value())
				{
					cemuLog_log(LogType::Force, "[Smash4Replay] Render finalize FAILED for '{}': {}", s_cliReplay.activeOutput, *closeErr);
					WritePlaybackStatusJsonAtomic("error", hud.replayPath, hud.currentFrame, hud.totalFrames, true, 1.0f, hud.driftCount, *closeErr,
					                              hud.startFrame, hud.endFrame, hud.seekFromFrame);
					s_cliReplay.lastStatusState = "error";
				}
				else
				{
					cemuLog_log(LogType::Force, "[Smash4Replay] Render COMPLETE '{}' (clips={}, framesWritten={})",
					            s_cliReplay.activeOutput, s_cliReplay.renderedCount, writtenFrames);
					WritePlaybackStatusJsonAtomic("ended", hud.replayPath, hud.currentFrame, hud.totalFrames, true, 1.0f, hud.driftCount, {},
					                              hud.startFrame, hud.endFrame, hud.seekFromFrame);
					s_cliReplay.lastStatusState = "ended";
				}
				s_cliReplay.lastStatusWriteMs = nowMs;

				if (!s_cliReplay.isCommDriven)
				{
					Rollback::ResetReplayPlaybackAudioMute();
					TCL::Rollback_WaitGpuIdle(true);
					cemuLog_waitForFlush();
					std::_Exit(closeErr.has_value() ? 1 : 0);
				}
				return;
			}

			// 5. Keep `<comm>.status.json` / `FORGLORY_PLAYBACK_STATUS_FILE` fresh and handle clean exit.
			if (hud.exitRequested)
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (s_cliReplay.activeRenderOpen)
				{
					(void)smash4_online::global_clip_recorder().close(true);
					s_cliReplay.activeRenderOpen = false;
				}
#endif
				WritePlaybackStatusJsonAtomic(
					"close", hud.replayPath, hud.currentFrame, hud.totalFrames,
					hud.paused, hud.speed, hud.driftCount, {}, hud.startFrame, hud.endFrame, hud.seekFromFrame);
				cemuLog_log(LogType::Force,
					"[Smash4Replay] Clean exit requested (frame={}/{}, mismatches={})",
					hud.currentFrame, hud.totalFrames, hud.driftCount);
				Rollback::ResetReplayPlaybackAudioMute();
				TCL::Rollback_WaitGpuIdle(true);
				cemuLog_waitForFlush();
				std::_Exit(0);
			}

			if (hud.active)
			{
				const std::string curStateStr = hud.seeking ? "seeking" : (hud.reachedEnd ? "ended" : "playing");
				const bool dirty = s_overlayBridge.statusDirty.load(std::memory_order_acquire);
				const uint64_t intervalMs = hud.renderMode ? 200u : 400u;
				if (dirty || curStateStr != s_cliReplay.lastStatusState || (nowMs - s_cliReplay.lastStatusWriteMs) >= intervalMs)
				{
					WritePlaybackStatusJsonAtomic(
						curStateStr, hud.replayPath, hud.currentFrame, hud.totalFrames,
						hud.paused, hud.speed, hud.driftCount, {}, hud.startFrame, hud.endFrame, hud.seekFromFrame);
					s_cliReplay.lastStatusState = curStateStr;
					s_cliReplay.lastStatusWriteMs = nowMs;
				}
			}
		}
	} // namespace

	void TickCliReplayLifecycle(uint64_t /*bootFrame*/, const std::string& curScene)
	{
		if (!IsCliReplayModeEnabled())
			return;

		// 1. Cold-boot bypass: mask menus behind dark curtain and jump straight to CSS -> BaseSnapshot.
		if (!Rollback::HasBaseSnapshot())
		{
			if (!g_inMeleeScene.load(std::memory_order_acquire))
			{
				if (!g_bootJoinCurtainActive.load(std::memory_order_acquire))
					ArmBootJoinCurtain("Loading Replay...");
				if (s_cliReplay.lastStatusState.empty())
				{
					const auto rf = LaunchSettings::GetReplayFile();
					if (rf.has_value())
					{
						std::string replayUtf8;
						try
						{
							const auto u8Path = rf->u8string();
							replayUtf8.assign(reinterpret_cast<const char*>(u8Path.data()), u8Path.size());
						}
						catch (...)
						{
						}
						WritePlaybackStatusJsonAtomic(
							"loading",
							replayUtf8,
							0, 0u, false, 1.0f, 0u);
						s_cliReplay.lastStatusState = "loading";
						s_cliReplay.lastStatusWriteMs = SteadyNowMs();
					}
				}
			}

			if (!s_cliReplay.cssTransitionSent.load(std::memory_order_acquire) &&
			    g_sceneMgrThis >= 0x01000000u &&
			    curScene == "MenuButtonSequenceScene" &&
			    !g_pendingMenuSeqToCss.load(std::memory_order_acquire) &&
			    !g_pendingMenuViewExit.load(std::memory_order_acquire))
			{
				s_cliReplay.cssTransitionSent.store(true, std::memory_order_release);
				Detail::DispatchPlaybackColdBootToCss("Loading Replay...");
				cemuLog_log(LogType::Force, "[Smash4Replay] CLI --replay boot: transitioning MenuButtonSequenceScene -> MeleeLocalSequenceScene for BaseSnapshot");
			}
			return;
		}

		// 2. BaseSnapshot is ready: launch replay directly into BattleScene once.
		if (!s_cliReplay.launched.exchange(true, std::memory_order_acq_rel))
		{
			std::string err;
			if (!StartReplayPlaybackFromLaunchSettings(&err))
			{
				const auto action = DecideFailedCliReplayLaunchAction(LaunchSettings::ReplayExitOnEndEnabled());
				if (action.clearBootCurtain)
					ClearBootJoinCurtain();
				if (action.resetReplayAudioMute)
					Rollback::ResetReplayPlaybackAudioMute();
				if (action.exitProcessWithFailure)
				{
					TCL::Rollback_WaitGpuIdle(true);
					cemuLog_waitForFlush();
					std::_Exit(1);
				}
				if (action.requestCleanClose)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Replay] Interactive CLI --replay blocked/failed ('{}') -> cleared boot curtain and requesting clean Cemu close",
						err);
#if defined(ENABLE_4GLORY_PLUGIN)
					(void)ForGloryOnline::CoreBackend::RequestCleanClose();
#endif
				}
			}
			return;
		}

		TickReplayHostBridge();
	}
} // namespace Smash4Online
