#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/Online/Smash4/Smash4AudioRollbackCore.h"
#include "Cafe/Online/Smash4/Smash4Internal.h"

#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cemu/Logging/CemuLogging.h"

#include <array>
#include <cstdlib>
#include <cstring>

namespace Smash4AudioRollback
{
	namespace
	{
		Core g_core;
		FiberDepthTable g_bgmDepth;
		FiberDepthTable g_internalDepth;
		bool g_hooksRegistered = false;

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
		                      const std::vector<uint32_t>& objs,
		                      uint32_t sessionGen) noexcept
		{
			if (objs.empty() || !memory_base)
				return;
			const uint32_t stopScratchVa = Smash4Online::Detail::VaNusStopTempHandleScratch();
			if (stopScratchVa == 0u || !memory_isAddressRangeAccessible(stopScratchVa, 12u))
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
			for (uint32_t obj : objs)
			{
				Rollback::EnsureWritable(memory_base + stopScratchVa, 12u);
				WriteBe32(memory_base, stopScratchVa + 0u, obj);
				WriteBe32(memory_base, stopScratchVa + 4u, sessionGen);
				WriteBe32(memory_base, stopScratchVa + 8u, V304::kNusHandleMagic);
				PoyoBridge::CallGuest(ctx, V304::kNuscStopVa, stopScratchVa, 0u);
			}
			Rollback::EnsureWritable(memory_base + stopScratchVa, 12u);
			std::memset(memory_base + stopScratchVa, 0, 12u);
			g_internalDepth.Leave(curThreadVa);

			for (uint32_t i = 0; i < 8u; ++i)
			{
				ctx.gpr[3u + i] = savedGpr[i];
				PoyoBridge::WriteGuestFprPs0(ctx, 1u + i, savedFpr[i]);
			}
		}

		PoyoBridge::GuestHookAction HandleNuscPlayCommon(PoyoBridge::GuestHookContext& ctx, bool isPlayEx) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (g_internalDepth.Depth(curThreadVa) > 0)
				return PoyoBridge::GuestHookAction::RunOriginal;

			const uint32_t outHandle = ctx.gpr[3];
			const uint32_t bankHandle = ctx.gpr[4];
			const uint32_t soundId = ctx.gpr[5];
			const uint32_t paramsHandle = isPlayEx ? ctx.gpr[6] : 0u;
			const bool isBgmCtx = (g_bgmDepth.Depth(curThreadVa) > 0);

			const PlayDecision d = g_core.OnPlayBegin(
				memory_base, &MemValidCb, nullptr,
				bankHandle, soundId, isPlayEx, paramsHandle, curThreadVa, isBgmCtx);
			if (d.skipTracking)
				return PoyoBridge::GuestHookAction::RunOriginal;

			if (d.matchedExisting)
			{
				if (outHandle != 0u && memory_isAddressRangeAccessible(outHandle, 12u))
				{
					// Re-attach caller handle to already-playing NUSound2 object without re-triggering audio.
					// Keep g_internalDepth at 0 so HandleBind/HandleRelease track the exact refcount delta.
					const uint32_t bindRc = PoyoBridge::CallGuest(
						ctx, V304::kNuscHandleBindVa, outHandle, d.matchedObj, d.sessionGen);
					ctx.gpr[3] = bindRc;
				}
				else
				{
					ctx.gpr[3] = 0u;
				}
				return PoyoBridge::GuestHookAction::Return;
			}

			const uint32_t playScratchVa = Smash4Online::Detail::VaNusPlayTempHandleScratch();
			const bool useTmp = (outHandle == 0u && d.bankValid && playScratchVa != 0u &&
			                     memory_isAddressRangeAccessible(playScratchVa, 12u));
			if (useTmp)
			{
				Rollback::EnsureWritable(memory_base + playScratchVa, 12u);
				std::memset(memory_base + playScratchVa, 0, 12u);
				ctx.gpr[3] = playScratchVa;
			}

			PoyoBridge::CallOriginal(ctx);
			const uint32_t rc = ctx.gpr[3];
			const uint32_t readHandle = useTmp ? playScratchVa : outHandle;
			if (rc == 0u && d.bankValid && readHandle != 0u)
				g_core.OnPlayAfterOrig(memory_base, &MemValidCb, nullptr, rc, d, soundId, readHandle);

			if (useTmp)
			{
				// Release temporary scratch handle cleanly (playScratchVa is excluded from delta tracking).
				PoyoBridge::CallGuest(ctx, V304::kNuscHandleReleaseVa, playScratchVa);
				Rollback::EnsureWritable(memory_base + playScratchVa, 12u);
				std::memset(memory_base + playScratchVa, 0, 12u);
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

		PoyoBridge::GuestHookAction HookNuscStop(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (g_internalDepth.Depth(curThreadVa) > 0)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (g_core.ShouldSuppressStopOrKeyOff(memory_base, &MemValidCb, nullptr, ctx.gpr[3], false, curThreadVa))
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookNuscKeyOff(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			if (g_internalDepth.Depth(curThreadVa) > 0)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (g_core.ShouldSuppressStopOrKeyOff(memory_base, &MemValidCb, nullptr, ctx.gpr[3], true, curThreadVa))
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
			if (g_internalDepth.Depth(curThreadVa) > 0)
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
			if (g_internalDepth.Depth(curThreadVa) > 0)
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
			if (!g_core.IsActiveFast() || !memory_base)
				return PoyoBridge::GuestHookAction::RunOriginal;
			std::vector<uint32_t> toStop;
			uint32_t sessionGen = 0u;
			g_core.OnBankUnloadBegin(memory_base, &MemValidCb, nullptr, ctx.gpr[3], toStop, sessionGen);
			if (!toStop.empty())
			{
				InvokeGuestStops(ctx, toStop, sessionGen);
				g_core.ReleaseStoppedPins(memory_base, &MemValidCb, nullptr, toStop);
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookBgmPlay(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_core.IsActiveFast())
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t curThreadVa = CurrentGuestThreadVa();
			g_bgmDepth.Enter(curThreadVa);
			PoyoBridge::CallOriginal(ctx);
			g_bgmDepth.Leave(curThreadVa);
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

		const bool ok =
			PoyoBridge::RegisterGuestHook(V304::kNuscPlayVa, &HookNuscPlay, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscPlayExVa, &HookNuscPlayEx, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscStopVa, &HookNuscStop, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscKeyOffVa, &HookNuscKeyOff, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscHandleBindVa, &HookNuscHandleBind, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kNuscHandleReleaseVa, &HookNuscHandleRelease, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kAppNusBankUnloadVa, &HookBankUnload, nullptr, false) &&
			PoyoBridge::RegisterGuestHook(V304::kAppBgmPlayVa, &HookBgmPlay, nullptr, false);

		if (!ok)
		{
			for (const auto& spec : V304::kAudioHooks)
				PoyoBridge::UnregisterGuestHook(spec.va);
			cemuLog_log(LogType::Force, "[Smash4AudioRb] RegisterGuestHook failed - rollback-free audio disabled");
			return;
		}

		g_hooksRegistered = true;
		g_core.SetHooksVerified(true);
		cemuLog_log(LogType::Force, "[Smash4AudioRb] Verified & armed 8/8 USA v304 NUSound2 rollback-free audio hooks (env={})",
			IsRollbackFreeAudioEnvEnabled() ? "on" : "off");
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
		if (wasActive)
		{
			const Stats st = g_core.GetStats();
			cemuLog_log(LogType::Force,
				"[Smash4AudioRb] Match summary: plays={} reattach={} newResim={} stopped={} bgmKept={} supStops={} bind={} rel={} refRb={} bankFlush={} pins={}/{}/{}",
				st.playsRecorded, st.reattachedSfx, st.newResimSfx, st.stoppedSfx,
				st.bgmPreserved, st.suppressedStops, st.bindOps, st.releaseOps,
				st.refcountRollbacks, st.bankUnloadsFlushed,
				st.pinsAcquired, st.pinsReleased, st.pinsActive);
		}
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

	void DrainPendingStops(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		if (!g_core.IsActiveFast() || g_core.PendingStopCount() == 0u)
			return;
		std::vector<uint32_t> objs;
		uint32_t sessionGen = 0u;
		if (!g_core.TakePendingStops(objs, sessionGen))
			return;
		InvokeGuestStops(ctx, objs, sessionGen);
		g_core.ReleaseStoppedPins(memory_base, &MemValidCb, nullptr, objs);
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
} // namespace Smash4AudioRollback
