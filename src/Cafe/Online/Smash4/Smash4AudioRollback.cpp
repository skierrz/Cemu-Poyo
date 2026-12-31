#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/Online/Smash4/Smash4AudioRollbackCore.h"
#include "Cafe/Online/Smash4/Smash4Internal.h"

#include "audio/IAudioAPI.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cemu/Logging/CemuLogging.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <shared_mutex>

namespace Smash4AudioRollback
{
	namespace
	{
		Core g_core;
		FiberDepthTable g_bgmDepth;
		FiberDepthTable g_internalDepth;
		FiberDepthTable g_bankUnloadDepth;
		bool g_hooksRegistered = false;
		AudioLatencyRing::Stats g_ringStatsAtMatchBegin{};
		bool g_hasRingStatsAtMatchBegin = false;
		std::mutex g_lastTelemetryMtx;
		AudioMatchTelemetry g_lastMatchTelemetry{};

		bool SnapshotTvRingStats(AudioLatencyRing::Stats& outStats) noexcept
		{
			std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
			if (!g_tvAudio)
				return false;
			return g_tvAudio->GetRingStats(outStats);
		}

		bool MemValidCb(uint32_t addr, uint32_t size, void*) noexcept
		{
			return memory_isAddressRangeAccessible(addr, size);
		}

		void WritePrepCb(uint32_t addr, uint32_t size, void*) noexcept
		{
			if (memory_base && memory_isAddressRangeAccessible(addr, size))
				Rollback::EnsureWritable(memory_base + addr, size);
		}

		uint32_t CurrentGuestThreadVa() noexcept
		{
			OSThread_t* t = coreinit::OSGetCurrentThread();
			if (!t || !MMU_IsInPPCMemorySpace(t))
				return 0u;
			return memory_getVirtualOffsetFromPointer(t);
		}

		bool IsRollbackFreeAudioEnvEnabled() noexcept
		{
			if (IsEnvDisabled(std::getenv("CEMU_ROLLBACK_FREE_AUDIO")))
				return false;
			if (IsEnvDisabled(std::getenv("SM4SHNET_ROLLBACK_FREE_AUDIO")))
				return false;
			return true;
		}

		void InvokeGuestStops(PoyoBridge::GuestHookContext& ctx,
		                      const std::vector<PendingStopCmd>& cmds,
		                      uint32_t sessionGen) noexcept
		{
			if (cmds.empty() || !memory_base)
				return;
			const uint32_t stopScratchVa = Smash4Online::Detail::VaNusStopTempHandleScratch();
			if (stopScratchVa == 0u || !memory_isAddressRangeAccessible(stopScratchVa, 16u))
				return;

			std::array<uint32_t, 8> savedGpr{};
			std::array<double, 8> savedFpr{};
			for (uint32_t i = 0; i < 8u; ++i)
			{
				savedGpr[i] = ctx.gpr[3u + i];
				savedFpr[i] = PoyoBridge::ReadGuestFprPs0(ctx, 1u + i);
			}

			const uint32_t curThreadVa = CurrentGuestThreadVa();
			g_internalDepth.Enter(curThreadVa);
			for (const PendingStopCmd& cmd : cmds)
			{
				Rollback::EnsureWritable(memory_base + stopScratchVa, 16u);
				PrepareTempSoundHandle(memory_base, stopScratchVa, cmd.objPtr, sessionGen);
				const uint32_t stopVa = cmd.isPause
					? V304::kNuscSoundPauseVa
					: (cmd.isBankHandle
						? (cmd.isKeyOff ? V304::kNuscKeyOffVa : V304::kNuscStopVa)
						: (cmd.isKeyOff ? V304::kNuscSoundKeyOffVa : V304::kNuscSoundStopVa));
				PoyoBridge::CallGuest(ctx, stopVa, stopScratchVa, cmd.fadeMs);
			}
			Rollback::EnsureWritable(memory_base + stopScratchVa, 16u);
			std::memset(memory_base + stopScratchVa, 0, 16u);
			g_internalDepth.Leave(curThreadVa);

			for (uint32_t i = 0; i < 8u; ++i)
			{
				ctx.gpr[3u + i] = savedGpr[i];
				PoyoBridge::WriteGuestFprPs0(ctx, 1u + i, savedFpr[i]);
			}
		}

		void InvokeGuestStops(PoyoBridge::GuestHookContext& ctx,
		                      const std::vector<uint32_t>& objs,
		                      uint32_t sessionGen) noexcept
		{
			if (objs.empty())
				return;
			std::vector<PendingStopCmd> cmds;
			cmds.reserve(objs.size());
			for (uint32_t obj : objs)
				cmds.push_back(PendingStopCmd{ obj, 0u, false, false, false });
			InvokeGuestStops(ctx, cmds, sessionGen);
		}

		void InvokeGuestSetVols(PoyoBridge::GuestHookContext& ctx,
		                        const std::vector<PendingVolCmd>& cmds,
		                        uint32_t sessionGen) noexcept
		{
			if (cmds.empty() || !memory_base)
				return;
			const uint32_t stopScratchVa = Smash4Online::Detail::VaNusStopTempHandleScratch();
			if (stopScratchVa == 0u || !memory_isAddressRangeAccessible(stopScratchVa, 16u))
				return;

			std::array<uint32_t, 8> savedGpr{};
			std::array<double, 8> savedFpr{};
			for (uint32_t i = 0; i < 8u; ++i)
			{
				savedGpr[i] = ctx.gpr[3u + i];
				savedFpr[i] = PoyoBridge::ReadGuestFprPs0(ctx, 1u + i);
			}

			const uint32_t curThreadVa = CurrentGuestThreadVa();
			g_internalDepth.Enter(curThreadVa);
			for (const PendingVolCmd& cmd : cmds)
			{
				Rollback::EnsureWritable(memory_base + stopScratchVa, 16u);
				PrepareTempSoundHandle(memory_base, stopScratchVa, cmd.objPtr, sessionGen);
				const uint32_t gprArgs[2] = { stopScratchVa, cmd.fadeMs };
				const double fprArg = static_cast<double>(cmd.targetDb);
				(void)PoyoBridge::CallGuestFull(ctx, V304::kNuscSoundSetVolVa, gprArgs, 2u, &fprArg, 1u);
			}
			Rollback::EnsureWritable(memory_base + stopScratchVa, 16u);
			std::memset(memory_base + stopScratchVa, 0, 16u);
			g_internalDepth.Leave(curThreadVa);

			for (uint32_t i = 0; i < 8u; ++i)
			{
				ctx.gpr[3u + i] = savedGpr[i];
				PoyoBridge::WriteGuestFprPs0(ctx, 1u + i, savedFpr[i]);
			}
		}

		void InvokeGuestBankUnloads(PoyoBridge::GuestHookContext& ctx,
		                            const std::vector<uint32_t>& bankImpls) noexcept
		{
			if (bankImpls.empty() || !memory_base)
				return;

			std::array<uint32_t, 8> savedGpr{};
			std::array<double, 8> savedFpr{};
			for (uint32_t i = 0; i < 8u; ++i)
			{
				savedGpr[i] = ctx.gpr[3u + i];
				savedFpr[i] = PoyoBridge::ReadGuestFprPs0(ctx, 1u + i);
			}

			const uint32_t curThreadVa = CurrentGuestThreadVa();
			for (uint32_t bankImpl : bankImpls)
			{
				if (bankImpl == 0u ||
				    !memory_isAddressRangeAccessible(bankImpl, V304::kAppNusBankImplLoadedFlagOff + 1u))
					continue;
				if (memory_base[bankImpl + V304::kAppNusBankImplLoadedFlagOff] == 0u)
					continue;
				std::vector<uint32_t> toStop;
				uint32_t sessionGen = 0u;
				g_core.OnBankUnloadBegin(memory_base, &MemValidCb, nullptr, bankImpl, toStop, sessionGen, nullptr, true);
				if (!toStop.empty())
				{
					InvokeGuestStops(ctx, toStop, sessionGen);
					g_core.ReleaseStoppedPins(memory_base, &MemValidCb, nullptr, toStop);
				}
				g_internalDepth.Enter(curThreadVa);
				g_bankUnloadDepth.Enter(curThreadVa);
				PoyoBridge::CallGuest(ctx, V304::kAppNusBankUnloadVa, bankImpl);
				g_bankUnloadDepth.Leave(curThreadVa);
				g_internalDepth.Leave(curThreadVa);
			}

			for (uint32_t i = 0; i < 8u; ++i)
			{
				ctx.gpr[3u + i] = savedGpr[i];
				PoyoBridge::WriteGuestFprPs0(ctx, 1u + i, savedFpr[i]);
			}
		}

		PoyoBridge::GuestHookAction HandleNuscPlayCommon(PoyoBridge::GuestHookContext& ctx, bool isPlayEx) noexcept
		{
			if (!memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (g_internalDepth.Depth(curThreadVa) > 0)
				return PoyoBridge::GuestHookAction::RunOriginal;

			const PlayCallArgs args = DecodePlayCallArgs(ctx.gpr, isPlayEx);
			const bool isBgmCtx = (g_bgmDepth.Depth(curThreadVa) > 0);

			// Pre-match BGM starts during stage loading before OnMatchBegin arms rollback.
			// Observe bank + voice handle so BGM protection covers pre-match music too.
			if (!g_core.IsActiveFast())
			{
				if (!isBgmCtx)
					return PoyoBridge::GuestHookAction::RunOriginal;
				PoyoBridge::CallOriginal(ctx);
				if (ctx.gpr[3] == 0u)
					g_core.ObservePreMatchBgmPlay(memory_base, &MemValidCb, nullptr, args.bankHandle, args.outHandle);
				return PoyoBridge::GuestHookAction::Return;
			}

			const PlayDecision d = g_core.OnPlayBegin(
				memory_base, &MemValidCb, nullptr,
				args.bankHandle, args.soundId, isPlayEx, args.paramsHandle, curThreadVa, isBgmCtx);
			if (d.skipTracking)
			{
				if (!d.observeExcludedBgm || args.outHandle == 0u)
					return PoyoBridge::GuestHookAction::RunOriginal;
				PoyoBridge::CallOriginal(ctx);
				if (ctx.gpr[3] == 0u)
					g_core.ObserveBgmSoundHandle(memory_base, &MemValidCb, nullptr, args.outHandle);
				return PoyoBridge::GuestHookAction::Return;
			}

			if (d.matchedExisting)
			{
				if (args.outHandle != 0u && memory_isAddressRangeAccessible(args.outHandle, 12u))
				{
					// Re-attach caller handle to already-playing NUSound2 object without re-triggering audio.
					// Keep g_internalDepth at 0 so HandleBind/HandleRelease track the exact refcount delta.
					const uint32_t bindRc = PoyoBridge::CallGuest(
						ctx, V304::kNuscHandleBindVa, args.outHandle, d.matchedObj);
					ctx.gpr[3] = bindRc;
				}
				else
				{
					ctx.gpr[3] = 0u;
				}
				return PoyoBridge::GuestHookAction::Return;
			}

			const uint32_t playScratchVa = Smash4Online::Detail::VaNusPlayTempHandleScratch();
			const bool useTmp = (args.outHandle == 0u && d.bankValid && playScratchVa != 0u &&
			                     memory_isAddressRangeAccessible(playScratchVa, 16u));
			if (useTmp)
			{
				Rollback::EnsureWritable(memory_base + playScratchVa, 16u);
				PrepareTempSoundHandle(memory_base, playScratchVa, 0u, 0u);
				ctx.gpr[args.outHandleGprIndex] = playScratchVa;
			}

			PoyoBridge::CallOriginal(ctx);
			const uint32_t rc = ctx.gpr[3];
			const uint32_t readHandle = useTmp ? playScratchVa : args.outHandle;
			if (rc == 0u && d.bankValid && readHandle != 0u)
				g_core.OnPlayAfterOrig(memory_base, &MemValidCb, nullptr, rc, d, args.soundId, readHandle);

			if (useTmp)
			{
				// Release temporary scratch handle cleanly AFTER pinning objPtr (playScratchVa is excluded from delta tracking).
				g_internalDepth.Enter(curThreadVa);
				PoyoBridge::CallGuest(ctx, V304::kNuscHandleReleaseVa, playScratchVa);
				g_internalDepth.Leave(curThreadVa);
				Rollback::EnsureWritable(memory_base + playScratchVa, 16u);
				std::memset(memory_base + playScratchVa, 0, 16u);
				ctx.gpr[3] = rc;
			}
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookNuscPlay(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			return HandleNuscPlayCommon(ctx, false);
		}

		PoyoBridge::GuestHookAction HookNuscPlayEx(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			return HandleNuscPlayCommon(ctx, true);
		}

		PoyoBridge::GuestHookAction HandleNuscStopCommon(PoyoBridge::GuestHookContext& ctx,
		                                                 bool isKeyOff,
		                                                 bool isBankHandle) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (V304::ShouldBypassStopHook(g_internalDepth.Depth(curThreadVa), g_bankUnloadDepth.Depth(curThreadVa)))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const StopAction action = g_core.EvaluateStopOrKeyOff(
				memory_base, &MemValidCb, nullptr,
				ctx.gpr[3], ctx.gpr[4], isKeyOff, isBankHandle, curThreadVa,
				g_bgmDepth.Depth(curThreadVa) > 0);
			if (action != StopAction::AllowImmediate)
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookNuscStop(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			return HandleNuscStopCommon(ctx, false, true);
		}

		PoyoBridge::GuestHookAction HookNuscKeyOff(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			return HandleNuscStopCommon(ctx, true, true);
		}

		PoyoBridge::GuestHookAction HookNuscSoundStop(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			return HandleNuscStopCommon(ctx, false, false);
		}

		PoyoBridge::GuestHookAction HookNuscSoundKeyOff(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			return HandleNuscStopCommon(ctx, true, false);
		}

		PoyoBridge::GuestHookAction HookNuscSoundKeyOn(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (V304::ShouldBypassStopHook(g_internalDepth.Depth(curThreadVa), g_bankUnloadDepth.Depth(curThreadVa)))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const StopAction action = g_core.EvaluateKeyOn(
				memory_base, &MemValidCb, nullptr, ctx.gpr[3], curThreadVa,
				g_bgmDepth.Depth(curThreadVa) > 0);
			if (action != StopAction::AllowImmediate)
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookNuscSoundPause(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (V304::ShouldBypassStopHook(g_internalDepth.Depth(curThreadVa), g_bankUnloadDepth.Depth(curThreadVa)))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const StopAction action = g_core.EvaluatePause(
				memory_base, &MemValidCb, nullptr, ctx.gpr[3], ctx.gpr[4], curThreadVa,
				g_bgmDepth.Depth(curThreadVa) > 0);
			if (action != StopAction::AllowImmediate)
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookNuscHandleBind(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (V304::ShouldBypassHandleHook(g_internalDepth.Depth(curThreadVa), g_bankUnloadDepth.Depth(curThreadVa)))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t handle = ctx.gpr[3];
			const uint32_t obj = ctx.gpr[4];
			if (handle == Smash4Online::Detail::VaNusPlayTempHandleScratch() ||
			    handle == Smash4Online::Detail::VaNusStopTempHandleScratch())
				return PoyoBridge::GuestHookAction::RunOriginal;

			PoyoBridge::CallOriginal(ctx);
			g_core.OnHandleBindAfterOrig(memory_base, &MemValidCb, nullptr, handle, obj, ctx.gpr[3], curThreadVa);
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookNuscHandleRelease(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (V304::ShouldBypassHandleHook(g_internalDepth.Depth(curThreadVa), g_bankUnloadDepth.Depth(curThreadVa)))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t handle = ctx.gpr[3];
			if (handle == Smash4Online::Detail::VaNusPlayTempHandleScratch() ||
			    handle == Smash4Online::Detail::VaNusStopTempHandleScratch())
				return PoyoBridge::GuestHookAction::RunOriginal;

			g_core.OnHandleReleaseBeforeOrig(memory_base, &MemValidCb, nullptr, handle, curThreadVa);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookBankUnload(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (!g_core.IsActiveFast())
			{
				g_core.OnInactiveBankUnload(memory_base, &MemValidCb, nullptr, ctx.gpr[3]);
				return PoyoBridge::GuestHookAction::RunOriginal;
			}
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (g_internalDepth.Depth(curThreadVa) > 0)
				return PoyoBridge::GuestHookAction::RunOriginal;
			std::vector<uint32_t> toStop;
			uint32_t sessionGen = 0u;
			bool deferUnload = false;
			const bool callerFreesBank = (ctx.lr != nullptr && *ctx.lr == V304::kAppNusBankUnloadFreeCallerLr);
			g_core.OnBankUnloadBegin(memory_base, &MemValidCb, nullptr, ctx.gpr[3], toStop, sessionGen, &deferUnload, false, callerFreesBank);
			if (deferUnload)
				return PoyoBridge::GuestHookAction::Return;
			if (!toStop.empty())
			{
				InvokeGuestStops(ctx, toStop, sessionGen);
				g_core.ReleaseStoppedPins(memory_base, &MemValidCb, nullptr, toStop);
			}
			g_bankUnloadDepth.Enter(curThreadVa);
			PoyoBridge::CallOriginal(ctx);
			g_bankUnloadDepth.Leave(curThreadVa);
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookBgmStreamPlay(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			const uint32_t bgmStreamVa = ctx.gpr[3];
			const uint32_t arg4 = ctx.gpr[4];
			const uint32_t arg5 = ctx.gpr[5];
			const uint32_t arg6 = ctx.gpr[6];

			uint32_t prevObj = 0u;
			if (g_core.IsActiveFast() && g_internalDepth.Depth(curThreadVa) == 0 &&
			    bgmStreamVa != 0u &&
			    static_cast<uint64_t>(bgmStreamVa) + V304::kAppBgmStreamStructSize <= UINT32_MAX &&
			    memory_isAddressRangeAccessible(bgmStreamVa, V304::kAppBgmStreamStructSize))
			{
				uint32_t matchedObj = 0u;
				std::array<uint8_t, V304::kAppBgmStreamStructSize> snapBytes{};
				if (g_core.OnBgmStreamPlayBegin(
					    memory_base, &MemValidCb, nullptr,
					    bgmStreamVa, arg4, arg5, arg6, curThreadVa, matchedObj, snapBytes))
				{
					Rollback::EnsureWritable(memory_base + bgmStreamVa, V304::kAppBgmStreamStructSize);
					// Restore non-handle BgmStream fields [0x00..0x07] and [0x1C..0x33], then
					// re-bind the SoundHandle at +0x08 via Handle::Bind so exact refcount deltas stay tracked.
					std::memcpy(memory_base + bgmStreamVa, snapBytes.data(), V304::kAppBgmStreamHandleOff);
					constexpr uint32_t kTailOff = 0x1Cu;
					std::memcpy(memory_base + bgmStreamVa + kTailOff,
						snapBytes.data() + kTailOff,
						V304::kAppBgmStreamStructSize - kTailOff);
					(void)PoyoBridge::CallGuest(
						ctx, V304::kNuscHandleBindVa, bgmStreamVa + V304::kAppBgmStreamHandleOff, matchedObj);
					return PoyoBridge::GuestHookAction::Return;
				}
				const uint32_t handleVa = bgmStreamVa + V304::kAppBgmStreamHandleOff;
				if (memory_isAddressRangeAccessible(handleVa, 12u) &&
				    ReadBe32(memory_base, handleVa + 8u) == V304::kNusHandleMagic)
				{
					prevObj = ReadBe32(memory_base, handleVa + 0u);
				}
				std::vector<uint32_t> orphanStops;
				uint32_t orphanSessionGen = 0u;
				g_core.PrepareBgmStreamPlayReplace(
					memory_base, &MemValidCb, nullptr, bgmStreamVa, curThreadVa, orphanStops, orphanSessionGen);
				if (!orphanStops.empty())
				{
					InvokeGuestStops(ctx, orphanStops, orphanSessionGen);
					g_core.ReleaseStoppedPins(memory_base, &MemValidCb, nullptr, orphanStops);
				}
			}

			g_bgmDepth.Enter(curThreadVa);
			PoyoBridge::CallOriginal(ctx);
			g_bgmDepth.Leave(curThreadVa);
			g_core.OnBgmStreamPlayAfterOrig(
				memory_base, &MemValidCb, nullptr, bgmStreamVa, arg4, arg5, arg6, curThreadVa, prevObj);
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookStreamSetVolFade(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (V304::ShouldBypassStopHook(g_internalDepth.Depth(curThreadVa), g_bankUnloadDepth.Depth(curThreadVa)))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t streamObjVa = ctx.gpr[3];
			const uint32_t fadeFrames = ctx.gpr[4];
			const double linearVolD = PoyoBridge::ReadGuestFprPs0(ctx, 1u);
			const float linearVol = static_cast<float>(linearVolD);
			const bool isSilent = (!std::isfinite(linearVol) || linearVol <= 0.001f);
			float targetDb = 0.0f;
			if (isSilent)
			{
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				g_internalDepth.Enter(curThreadVa);
				const auto dbRes = PoyoBridge::CallGuestFull(ctx, V304::kNuscLinearToDbVa, nullptr, 0u, &linearVolD, 1u);
				g_internalDepth.Leave(curThreadVa);
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				PoyoBridge::WriteGuestFprPs0(ctx, 1u, linearVolD);
				targetDb = static_cast<float>(dbRes.f1);
			}
			else
			{
				targetDb = 20.0f * std::log10(linearVol);
			}
			const VolFadeAction action = g_core.EvaluateStreamSetVol(
				memory_base, &MemValidCb, nullptr,
				streamObjVa, targetDb, fadeFrames, isSilent, curThreadVa,
				g_bgmDepth.Depth(curThreadVa) > 0);
			if (action == VolFadeAction::DeferSilentUntilConfirm)
			{
				if (memory_isAddressRangeAccessible(streamObjVa + V304::kAppStreamVol0Off, 4u))
				{
					Rollback::EnsureWritable(memory_base + streamObjVa + V304::kAppStreamVol0Off, 4u);
					WriteBeFloat(memory_base, streamObjVa + V304::kAppStreamVol0Off, targetDb);
				}
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookStreamSetVol2(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (V304::ShouldBypassStopHook(g_internalDepth.Depth(curThreadVa), g_bankUnloadDepth.Depth(curThreadVa)))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t streamObjVa = ctx.gpr[3];
			const uint32_t fadeFrames = ctx.gpr[4];
			const float dbVol = static_cast<float>(PoyoBridge::ReadGuestFprPs0(ctx, 1u));
			const bool isSilent = (!std::isfinite(dbVol) || dbVol <= -60.0f);
			const VolFadeAction action = g_core.EvaluateStreamSetVol(
				memory_base, &MemValidCb, nullptr,
				streamObjVa, dbVol, fadeFrames, isSilent, curThreadVa,
				g_bgmDepth.Depth(curThreadVa) > 0);
			if (action == VolFadeAction::DeferSilentUntilConfirm)
			{
				if (memory_isAddressRangeAccessible(streamObjVa + V304::kAppStreamVol0Off, 4u))
				{
					Rollback::EnsureWritable(memory_base + streamObjVa + V304::kAppStreamVol0Off, 4u);
					WriteBeFloat(memory_base, streamObjVa + V304::kAppStreamVol0Off, dbVol);
				}
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookBgmPlayerUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (g_internalDepth.Depth(curThreadVa) > 0)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t bgmPlayerVa = ctx.gpr[3];
			g_core.OnBgmPlayerUpdateBegin(memory_base, &MemValidCb, nullptr, bgmPlayerVa, curThreadVa);
			PoyoBridge::CallOriginal(ctx);
			g_core.OnBgmPlayerUpdateAfterOrig(memory_base, &MemValidCb, nullptr, bgmPlayerVa, curThreadVa);
			return PoyoBridge::GuestHookAction::Return;
		}
	} // namespace

	void ArmHooks() noexcept
	{
		g_core.SetWritePrep(&WritePrepCb, nullptr);
		g_core.SetHooksVerified(false);
		g_hooksRegistered = false;

		if (!PoyoBridge::IsEnabled())
			return;

		// Fail-closed: verify every USA v304 NUSound2 sig4 before registering any hook.
		for (const auto& spec : V304::kAudioHooks)
		{
			if (!PoyoBridge::VerifyGuestSig4(spec.va, spec.sig4))
			{
				cemuLog_log(LogType::Force, "[Smash4AudioRb] sig4 mismatch at 0x{:08x} ({}) - rollback-free audio disabled",
					spec.va, spec.name);
				return;
			}
		}
		for (const auto& spec : V304::kAudioAuxCalleeSpecs)
		{
			if (!PoyoBridge::VerifyGuestSig4(spec.va, spec.sig4))
			{
				cemuLog_log(LogType::Force, "[Smash4AudioRb] callee sig4 mismatch at 0x{:08x} ({}) - rollback-free audio disabled",
					spec.va, spec.name);
				return;
			}
		}

		const bool ok =
			PoyoBridge::RegisterGuestHook(V304::kNuscPlayVa, &HookNuscPlay, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscPlayExVa, &HookNuscPlayEx, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscStopVa, &HookNuscStop, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscKeyOffVa, &HookNuscKeyOff, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscSoundStopVa, &HookNuscSoundStop, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscSoundKeyOffVa, &HookNuscSoundKeyOff, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscSoundKeyOnVa, &HookNuscSoundKeyOn, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscSoundPauseVa, &HookNuscSoundPause, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscHandleBindVa, &HookNuscHandleBind, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscHandleReleaseVa, &HookNuscHandleRelease, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kAppNusBankUnloadVa, &HookBankUnload, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kAppBgmStreamPlayVa, &HookBgmStreamPlay, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kAppStreamSetVolFadeVa, &HookStreamSetVolFade, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kAppStreamSetVol2Va, &HookStreamSetVol2, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kAppBgmPlayerUpdateVa, &HookBgmPlayerUpdate, nullptr, false);

		if (!ok)
		{
			for (const auto& spec : V304::kAudioHooks)
				PoyoBridge::UnregisterGuestHook(spec.va);
			cemuLog_log(LogType::Force, "[Smash4AudioRb] RegisterGuestHook failed - rollback-free audio disabled");
			return;
		}

		g_hooksRegistered = true;
		g_core.SetHooksVerified(true);
		if (memory_base)
			g_core.ObserveBgmPlayerSingleton(memory_base, &MemValidCb, nullptr);
		cemuLog_log(LogType::Force, "[Smash4AudioRb] Verified & armed {}/{} USA v304 NUSound2 rollback-free audio hooks (env={})",
			V304::kAudioHookCount, V304::kAudioHookCount, IsRollbackFreeAudioEnvEnabled() ? "on" : "off");
	}

	void Shutdown() noexcept
	{
		if (g_core.IsActiveFast())
			OnMatchEnd();
		if (g_hooksRegistered)
		{
			for (const auto& spec : V304::kAudioHooks)
				PoyoBridge::UnregisterGuestHook(spec.va);
			g_hooksRegistered = false;
		}
		g_bgmDepth.Clear();
		g_internalDepth.Clear();
		g_bankUnloadDepth.Clear();
		g_hasRingStatsAtMatchBegin = false;
		g_ringStatsAtMatchBegin = AudioLatencyRing::Stats{};
		{
			std::lock_guard lk(g_lastTelemetryMtx);
			g_lastMatchTelemetry = AudioMatchTelemetry{};
		}
		g_core.Reset();
	}

	bool IsActive() noexcept
	{
		return g_core.IsActiveFast();
	}

	void OnMatchBegin(bool isGameplayMode, bool isFullRamVerify, uint32_t axIstThreadVa) noexcept
	{
		g_bgmDepth.Clear();
		g_internalDepth.Clear();
		g_bankUnloadDepth.Clear();
		g_ringStatsAtMatchBegin = AudioLatencyRing::Stats{};
		g_hasRingStatsAtMatchBegin = SnapshotTvRingStats(g_ringStatsAtMatchBegin);
		{
			std::lock_guard lk(g_lastTelemetryMtx);
			g_lastMatchTelemetry = AudioMatchTelemetry{};
		}
		const bool envEnabled = IsRollbackFreeAudioEnvEnabled();
		const bool armed = g_core.BeginMatch(
			memory_base, &MemValidCb, nullptr,
			isGameplayMode, isFullRamVerify, envEnabled, axIstThreadVa);
		if (armed)
		{
			std::vector<std::pair<uint32_t, uint32_t>> pageExcl;
			std::vector<std::pair<uint32_t, uint32_t>> subPage;
			std::vector<uint32_t> thr;
			g_core.CollectExcludedRamSpans(pageExcl, subPage);
			g_core.CollectExcludedThreads(thr);
			size_t pageBytes = 0;
			for (const auto& r : pageExcl)
				pageBytes += (r.second - r.first);
			size_t subBytes = 0;
			for (const auto& r : subPage)
				subBytes += (r.second - r.first);
			cemuLog_log(LogType::Force,
				"[Smash4AudioRb] Match armed: rollback-free audio ACTIVE (pageExcl={} spans {:.1f} KiB, subPage={} spans {} B, exclThreads={})",
				pageExcl.size(), static_cast<double>(pageBytes) / 1024.0, subPage.size(), subBytes, thr.size());
		}
	}

	void OnMatchEnd() noexcept
	{
		const bool wasActive = g_core.IsActiveFast();
		g_core.EndMatch(memory_base, &MemValidCb, nullptr);
		g_bgmDepth.Clear();
		g_internalDepth.Clear();
		g_bankUnloadDepth.Clear();
		if (wasActive)
		{
			AudioLatencyRing::Stats ringDelta{};
			AudioLatencyRing::Stats ringEnd{};
			if (SnapshotTvRingStats(ringEnd))
			{
				ringDelta = g_hasRingStatsAtMatchBegin
					? AudioLatencyRing::ComputeStatsDelta(ringEnd, g_ringStatsAtMatchBegin)
					: ringEnd;
			}
			const Stats st = g_core.GetStats();
			{
				std::lock_guard lk(g_lastTelemetryMtx);
				g_lastMatchTelemetry.valid = true;
				g_lastMatchTelemetry.plays = st.playsRecorded;
				g_lastMatchTelemetry.bgmDefers = st.bgmStopsDeferred;
				g_lastMatchTelemetry.ringUnderruns = ringDelta.underrunEvents;
				g_lastMatchTelemetry.leakedPins = st.pinsActive;
			}
			cemuLog_log(LogType::Force,
				"[Smash4AudioRb] Match summary: plays={} reattach={} newResim={} stopped={} bgmKept={} supStops={} bind={} rel={} refRb={} bankFlush={} pins={}/{}/{} bgmDefer={} bgmCancel={} bgmKeyOnCancel={} bgmKeyOnSup={} bgmExec={} bgmVolDefer={} bgmVolCancel={} bgmVolRestore={} bgmVolExec={} bgmLoopGuard={} bgmBankDefer={} bgmBankExec={} ringUnderrun={} ringOverflow={} ringSoftTrim={} ringReprime={} ringFade={} ringRb={}",
				st.playsRecorded, st.reattachedSfx, st.newResimSfx, st.stoppedSfx,
				st.bgmPreserved, st.suppressedStops, st.bindOps, st.releaseOps,
				st.refcountRollbacks, st.bankUnloadsFlushed,
				st.pinsAcquired, st.pinsReleased, st.pinsActive,
				st.bgmStopsDeferred, st.bgmStopsCancelledOnRollback,
				st.bgmStopsCancelledOnKeyOn, st.bgmKeyOnSuppressed, st.bgmStopsExecuted,
				st.bgmVolFadesDeferred, st.bgmVolFadesCancelledOnRollback,
				st.bgmVolRestoredOnRollback, st.bgmVolFadesExecuted, st.bgmLoopWrapGuarded,
				st.bgmBankUnloadsDeferred, st.bgmBankUnloadsExecuted,
				ringDelta.underrunEvents, ringDelta.hardTrims, ringDelta.softTrims,
				ringDelta.reprimeEvents, ringDelta.transitionFades, ringDelta.rollbackNotes);
		}
		g_hasRingStatsAtMatchBegin = false;
		g_ringStatsAtMatchBegin = AudioLatencyRing::Stats{};
		Smash4Online::Detail::EmitVulkanShaderMatchSummaryOnce();
	}

	void OnBaseSnapshotRestored() noexcept
	{
		g_core.OnBaseSnapshotRestored();
		g_bgmDepth.Clear();
		g_internalDepth.Clear();
		g_bankUnloadDepth.Clear();
	}

	bool GetLastMatchTelemetry(AudioMatchTelemetry& out) noexcept
	{
		std::lock_guard lk(g_lastTelemetryMtx);
		if (!g_lastMatchTelemetry.valid)
			return false;
		out = g_lastMatchTelemetry;
		return true;
	}

	void OnBeforeRestore(int32_t targetFrame) noexcept
	{
		g_core.BeforeRestore(memory_base, &MemValidCb, nullptr, targetFrame);
	}

	void OnFrameBegin(int32_t frame, bool isResim) noexcept
	{
		g_core.BeginFrame(frame, isResim);
	}

	void OnFrameEnd(int32_t frame, bool isResim) noexcept
	{
		g_core.EndFrame(memory_base, &MemValidCb, nullptr, frame, isResim);
	}

	void OnConfirmedFrame(int32_t confirmedFrame) noexcept
	{
		g_core.ConfirmFrame(memory_base, &MemValidCb, nullptr, confirmedFrame);
	}

	void OnMatchResultConfirmed() noexcept
	{
		g_core.OnMatchResultConfirmed();
	}

	void EnterInternalCall() noexcept
	{
		g_internalDepth.Enter(CurrentGuestThreadVa());
	}

	void LeaveInternalCall() noexcept
	{
		g_internalDepth.Leave(CurrentGuestThreadVa());
	}

	void DrainPendingStops(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		if (g_core.IsActiveFast())
		{
			if (g_core.PendingStopCount() != 0u)
			{
				std::vector<PendingStopCmd> cmds;
				uint32_t sessionGen = 0u;
				if (g_core.TakePendingStopCmds(cmds, sessionGen))
				{
					InvokeGuestStops(ctx, cmds, sessionGen);
					g_core.ReleaseStoppedCmdPins(memory_base, &MemValidCb, nullptr, cmds);
				}
				std::vector<PendingVolCmd> volCmds;
				uint32_t volSessionGen = 0u;
				if (g_core.TakePendingVolCmds(volCmds, volSessionGen))
				{
					InvokeGuestSetVols(ctx, volCmds, volSessionGen);
					g_core.ReleaseVolCmdPins(memory_base, &MemValidCb, nullptr, volCmds);
				}
				std::vector<uint32_t> bankImpls;
				if (g_core.TakePendingBankUnloads(bankImpls))
					InvokeGuestBankUnloads(ctx, bankImpls);
			}
		}
		// Flush any deferred BGM stops & bank unloads promoted during EndMatch() so stage
		// pinch BGM (e.g. Suzaku Castle final stock) never continues playing on the menu (#238).
		if (g_core.HasPostMatchPendingFast())
		{
			std::vector<PendingStopCmd> postCmds;
			uint32_t postSessionGen = 0u;
			if (g_core.TakePostMatchPendingStops(memory_base, &MemValidCb, nullptr, postCmds, postSessionGen))
			{
				InvokeGuestStops(ctx, postCmds, postSessionGen);
				g_core.ReleasePostMatchStoppedCmdPins(memory_base, &MemValidCb, nullptr, postCmds);
			}
			std::vector<uint32_t> postBanks;
			if (g_core.TakePostMatchPendingBankUnloads(postBanks))
				InvokeGuestBankUnloads(ctx, postBanks);
		}
	}

	void CollectExcludedRam(std::vector<std::pair<uint32_t, uint32_t>>& pageExcludedOut,
	                        std::vector<std::pair<uint32_t, uint32_t>>& subPagePreservedOut)
	{
		g_core.CollectExcludedRamSpans(pageExcludedOut, subPagePreservedOut);
	}

	void CollectExcludedThreads(std::vector<uint32_t>& threadGuestVasOut)
	{
		g_core.CollectExcludedThreads(threadGuestVasOut);
	}

	size_t CopyExcludedRawSpans(std::pair<uint32_t, uint32_t>* outSpans, size_t maxSpans) noexcept
	{
		return g_core.CopyExcludedRawSpans(outSpans, maxSpans);
	}
} // namespace Smash4AudioRollback
