#pragma once

// Rollback-free Namco NUSound2 (nusc) audio isolation, deduplicated SFX
// resimulation, refcount-reconciled SoundHandle lifetime tracking, and
// 4 KiB CoW page-exclusion / sub-page preservation span splitter for
// Smash 4 Wii U (USA v304 / v1.1.7).
//
// Header-only core shared by Cemu-Poyo (Smash4AudioRollback.cpp) and
// standalone headless audio unit tests (tests/audio_latency_test.cpp).
//
// Refcount Reconciliation Invariant:
//   *(be32*)(obj + 24) = R_internal(obj) + R_committed(obj)
//                      + sum_{F > C} delta[F][obj] + pin(obj)
// where:
//   - R_internal is held by NUSound2 internals inside excluded audio RAM.
//   - R_committed is net external SoundHandle refs from confirmed frames <= C.
//   - delta[F][obj] is net external HandleBind/HandleRelease delta on frame F > C.
//   - pin(obj) in {0, 1} is 1 iff pin_refs[obj] > 0 (held across any unconfirmed
//     delta[F], snd_history[F], or pending_stops entry).

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Smash4AudioRollback
{
	struct HookSpec
	{
		uint32_t va;
		std::array<uint32_t, 4> sig4;
		const char* name;
	};

	namespace V304
	{
		// Verified USA v304 cross_f.rpx Namco NUSound2 / app::NusBankImpl / BGM hooks.
		inline constexpr uint32_t kNuscPlayVa = 0x03672300u;
		inline constexpr uint32_t kNuscPlayExVa = 0x036723E8u;
		inline constexpr uint32_t kNuscStopVa = 0x03672D0Cu;         // nusc::BankHandle::Stop
		inline constexpr uint32_t kNuscKeyOffVa = 0x03672538u;       // nusc::BankHandle::KeyOff
		inline constexpr uint32_t kNuscSoundStopVa = 0x03678D0Cu;    // nusc::SoundHandle::Stop
		inline constexpr uint32_t kNuscSoundKeyOffVa = 0x03678C9Cu;  // nusc::SoundHandle::KeyOff
		inline constexpr uint32_t kNuscSoundKeyOnVa = 0x03678C2Cu;   // nusc::SoundHandle::KeyOn ('kyon')
		inline constexpr uint32_t kNuscSoundPauseVa = 0x03678EA8u;   // nusc::SoundHandle::Pause ('paus')
		inline constexpr uint32_t kNuscHandleBindVa = 0x03673424u;
		inline constexpr uint32_t kNuscHandleReleaseVa = 0x036733C0u;
		inline constexpr uint32_t kAppNusBankUnloadVa = 0x033EBC0Cu;
		// Verified USA v304 app::BgmStream::Play (0x02A626C8): plays stage/menu BGM streams
		// via 0x033F0F04/0x033F0C7C -> nusc::Stream::Play* and stores the 12-byte
		// nusc::SoundHandle at r3 + 0x08 (full struct fields updated across [0x00..0x33]).
		// NOTE: 0x0312086C is app::SoundSeq::Play (fighter/stage/item SFX banks, NOT BGM!).
		inline constexpr uint32_t kAppBgmStreamPlayVa = 0x02A626C8u;
		inline constexpr uint32_t kAppBgmPlayVa = kAppBgmStreamPlayVa;
		inline constexpr uint32_t kAppBgmStreamHandleOff = 0x08u;
		inline constexpr uint32_t kAppBgmStreamStructSize = 0x34u;
		// Verified USA v304 app::Stream::SetVolFade (0x033F0438), app::Stream::SetVol2 (0x033F05B8),
		// app::BgmPlayer::Update (0x0311A048), nusc::SoundHandle::SetVol (0x03678F18, FourCC 'volu'),
		// and nusc::LinearToDb (0x03677C5C).
		inline constexpr uint32_t kAppStreamSetVolFadeVa = 0x033F0438u;
		inline constexpr uint32_t kAppStreamSetVol2Va = 0x033F05B8u;
		inline constexpr uint32_t kAppBgmPlayerUpdateVa = 0x0311A048u;
		inline constexpr uint32_t kNuscSoundSetVolVa = 0x03678F18u;
		inline constexpr uint32_t kNuscLinearToDbVa = 0x03677C5Cu;
		inline constexpr uint32_t kAppStreamHandleOff = 0x04u;
		inline constexpr uint32_t kAppStreamVol0Off = 0x20u;
		inline constexpr uint32_t kAppStreamVol1Off = 0x24u;
		inline constexpr uint32_t kAppStreamVol2Off = 0x28u;
		inline constexpr uint32_t kAppStreamStructSize = 0x2Cu;
		inline constexpr uint32_t kAppBgmPlayerActiveFlagOff = 0x2DCu;
		inline constexpr uint32_t kAppBgmPlayerLastPosOff = 0x2E0u;
		inline constexpr uint32_t kAppBgmPlayerLoopCountOff = 0x2E8u;
		inline constexpr uint32_t kAppBgmPlayerStructMinSize = 0x2ECu;

		inline constexpr std::array<uint32_t, 4> kSigNuscPlay = {
			0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93E1001Cu
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscPlayEx = {
			0x7C0802A6u, 0x9421FFE0u, 0x93E1001Cu, 0x93C10018u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscStop = {
			0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x3FE08000u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscKeyOff = {
			0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x3FE08000u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscSoundStop = {
			0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x3FE08000u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscSoundKeyOff = {
			0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x3FE08000u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscSoundKeyOn = {
			0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x3FE08000u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscSoundPause = {
			0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x3FC08000u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscHandleBind = {
			0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x7C7E1B78u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscHandleRelease = {
			0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u
		};
		inline constexpr std::array<uint32_t, 4> kSigAppNusBankUnload = {
			0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x7C7E1B78u
		};
		inline constexpr std::array<uint32_t, 4> kSigAppBgmStreamPlay = {
			0x7C0802A6u, 0x9421FFB8u, 0x93C10040u, 0x7CBE2B78u
		};
		inline constexpr std::array<uint32_t, 4> kSigAppBgmPlay = kSigAppBgmStreamPlay;
		inline constexpr std::array<uint32_t, 4> kSigAppStreamSetVolFade = {
			0x7C0802A6u, 0x9421FFD8u, 0xDBE10018u, 0x13FFFCA0u
		};
		inline constexpr std::array<uint32_t, 4> kSigAppStreamSetVol2 = {
			0x7C0802A6u, 0x9421FFD8u, 0xDBE10018u, 0x13FFFCA0u
		};
		inline constexpr std::array<uint32_t, 4> kSigAppBgmPlayerUpdate = {
			0x9421FFC0u, 0xBF61001Cu, 0x7C0802A6u, 0xDBE10030u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscSoundSetVol = {
			0x9421FFD8u, 0x7C0802A6u, 0xDBE10018u, 0x13FFFCA0u
		};
		inline constexpr std::array<uint32_t, 4> kSigNuscLinearToDb = {
			0x7C0802A6u, 0x90010004u, 0x3D801020u, 0x9421FFF8u
		};

		inline constexpr size_t kAudioHookCount = 15u;
		inline constexpr std::array<HookSpec, kAudioHookCount> kAudioHooks = {{
			{ kNuscPlayVa, kSigNuscPlay, "nusc::Bank::Play" },
			{ kNuscPlayExVa, kSigNuscPlayEx, "nusc::Bank::PlayEx" },
			{ kNuscStopVa, kSigNuscStop, "nusc::BankHandle::Stop" },
			{ kNuscKeyOffVa, kSigNuscKeyOff, "nusc::BankHandle::KeyOff" },
			{ kNuscSoundStopVa, kSigNuscSoundStop, "nusc::SoundHandle::Stop" },
			{ kNuscSoundKeyOffVa, kSigNuscSoundKeyOff, "nusc::SoundHandle::KeyOff" },
			{ kNuscSoundKeyOnVa, kSigNuscSoundKeyOn, "nusc::SoundHandle::KeyOn" },
			{ kNuscSoundPauseVa, kSigNuscSoundPause, "nusc::SoundHandle::Pause" },
			{ kNuscHandleBindVa, kSigNuscHandleBind, "nusc::Handle::Bind" },
			{ kNuscHandleReleaseVa, kSigNuscHandleRelease, "nusc::Handle::Release" },
			{ kAppNusBankUnloadVa, kSigAppNusBankUnload, "app::NusBankImpl::Unload" },
			{ kAppBgmStreamPlayVa, kSigAppBgmStreamPlay, "app::BgmStream::Play" },
			{ kAppStreamSetVolFadeVa, kSigAppStreamSetVolFade, "app::Stream::SetVolFade" },
			{ kAppStreamSetVol2Va, kSigAppStreamSetVol2, "app::Stream::SetVol2" },
			{ kAppBgmPlayerUpdateVa, kSigAppBgmPlayerUpdate, "app::BgmPlayer::Update" },
		}};

		inline constexpr std::array<HookSpec, 2> kAudioAuxCalleeSpecs = {{
			{ kNuscSoundSetVolVa, kSigNuscSoundSetVol, "nusc::SoundHandle::SetVol" },
			{ kNuscLinearToDbVa, kSigNuscLinearToDb, "nusc::LinearToDb" },
		}};

		// Verified USA v304 app::Bgm and app::NusBankImpl struct offsets.
		inline constexpr uint32_t kAppBgmBankArrayOff = 0x0Cu;
		inline constexpr uint32_t kAppBgmBankSlotCount = 7u;
		inline constexpr uint32_t kAppBgmBankSlotStride = 0x0Cu;
		inline constexpr uint32_t kAppBgmCurrentHandleOff = 0x1370u;
		// Verified USA v304 app::BgmPlayer singleton holder pointer (0x03126F2C -> 0x0311A4F4 -> 0x0311A4C4).
		// *(be32*)kAppBgmPlayerHolderPtrVa -> holder; *(be32*)holder -> bgmPlayer; bgmPlayer + 0x10 = app::BgmStream.
		inline constexpr uint32_t kAppBgmPlayerHolderPtrVa = 0x102F7050u;
		inline constexpr uint32_t kAppBgmPlayerStreamOff = 0x10u;
		inline constexpr uint32_t kAppNusBankImplHandleOff = 0x08u;
		inline constexpr uint32_t kAppNusBankImplLoadedFlagOff = 0x30u;

		// Verified NUSound2 guest runtime globals and static RAM spans.
		inline constexpr uint32_t kNusSessionGenVa = 0x10446614u;
		inline constexpr uint32_t kNusHeapBaseVa = 0x1044662Cu;
		inline constexpr uint32_t kNusHeapSizeVa = 0x10446630u;
		inline constexpr uint32_t kNusInitializedVa = 0x104466B8u;
		inline constexpr uint32_t kNusBnfaPtrVa = 0x10446B5Cu;
		inline constexpr uint32_t kNusBnfaThreadOff = 112u;
		inline constexpr uint32_t kNusDeviceThreadVa = 0x104913C0u;
		inline constexpr uint32_t kNusFsClientVa = 0x1057BA28u;
		inline constexpr uint32_t kNusHandleMagic = 0x00876500u;
		inline constexpr uint32_t kNusObjRefCountOff = 24u;
		// Verified USA v304 nusc::SoundObj -> bankRef (+0x30) -> bankObj (+0x68) from 0x03682A1C.
		inline constexpr uint32_t kNusSoundObjBankRefOff = 0x30u;
		inline constexpr uint32_t kNusBankRefBankObjOff = 0x68u;
		// Caller 0x033ED534 clears bankImpl and frees its buffer immediately at LR 0x033ED558 after Unload returns.
		inline constexpr uint32_t kAppNusBankUnloadFreeCallerLr = 0x033ED558u;
		// Verified USA v304 NUSound2 vtables & fields for nusc::BankObj subclasses vs destroyed base nusc::NusObj:
		//  - 0x101F9228: nusc::BankObj (base)
		//  - 0x101FA264: nusc::Nus2BankObj (ctor 0x03683220)
		//  - 0x101FAAA0: nusc::Nus3BankObj (ctor 0x03685D74, used by all .nus3bank banks)
		inline constexpr uint32_t kNusObjVtableOff = 0x2Cu;
		inline constexpr uint32_t kNusBankObjUnloadedFlagOff = 0x41u;
		inline constexpr uint32_t kNusBankObjVtableVa = 0x101F9228u;
		inline constexpr uint32_t kNus2BankObjVtableVa = 0x101FA264u;
		inline constexpr uint32_t kNus3BankObjVtableVa = 0x101FAAA0u;
		inline constexpr uint32_t kNusObjBaseDtorVtableVa = 0x101F8C18u;

		inline constexpr bool IsValidBankObjVtableVa(uint32_t vtbl) noexcept
		{
			return vtbl == kNusBankObjVtableVa ||
			       vtbl == kNus2BankObjVtableVa ||
			       vtbl == kNus3BankObjVtableVa;
		}

		// Hook re-entrancy gating policy:
		// - Stop/KeyOff bypasses during both internal calls and live app::NusBankImpl::Unload
		//   so 0x033EBC4C (nusc::BankHandle::Stop) always executes immediately.
		// - Handle::Bind and Handle::Release bypass ONLY during internal calls (temp scratch
		//   handles and confirmed deferred BGM unloads) and MUST stay active during live
		//   unconfirmed app::NusBankImpl::Unload so 0x033EBCF4 (Handle::Release) pins BankObj
		//   in m_deltas until ConfirmFrame/EndMatch. Bypassing Handle::Release inside Unload
		//   drops BankObj+0x18 to 0 before frame confirmation, letting NusDeviceThread run
		//   ~BankObj()->~NusObj() (vtable 0x101F8C18: +0x24 returns 0, +0x54 is NULL) before
		//   rollback restores bankImpl->loaded=1 and resimulation jumps to 0x00000000 at 0x036725F4.
		inline constexpr bool ShouldBypassStopHook(int internalDepth, int bankUnloadDepth) noexcept
		{
			return internalDepth > 0 || bankUnloadDepth > 0;
		}

		inline constexpr bool ShouldBypassHandleHook(int internalDepth, int /*bankUnloadDepth*/) noexcept
		{
			return internalDepth > 0;
		}

		// Verified USA v304 app::SoundDevice custom stream file I/O pool (0x033F1398..0x033F1C84):
		// app::SoundDevice::Initialize (0x033F1A14) overrides NUSound2's built-in FS callbacks with
		// app::StreamFs{Open,Close,Seek,Read} (0x033F1520/0x033F15E8/0x033F16A4/0x033F1764) backed by:
		//  - 0x1056E488..0x1056FB88: app::GetFsClient(0) (0x032D0F88), 0x1700 B FSClient_t
		//    NOTE: FSClient[0] is SHARED with tracked Core 1 loaders (BgmPlayer track check 0x03116EE0
		//    and mw::shamo 0x0344E818/0x0344F300), so FSClient[0] MUST remain tracked! Instead,
		//    BeginMatch redirects StreamFsHandle[0..3]+0xA84 onto NUSound2's dedicated excluded
		//    FSClient_t (kNusFsClientVa = 0x1057BA28, registered by bnfl::Init 0x0369C9AC at boot).
		//  - 0x10576BC0..0x10576C00: 64 B DMA-aligned unaligned-read bounce buffer (0x033F17C0)
		//  - 0x10576C00..0x10576C20: g_streamFilePool[4] ({ uint32 handleObjPtr; uint8 inUse; })
		//  - 4x heap StreamFsHandle structs (0xA88 B each: FSCmdBlock_t [+0x000..+0xA7F],
		//    int32 fd [+0xA80], FSClient_t* [+0xA84]).
		inline constexpr uint32_t kAppFsClient0Va = 0x1056E488u;
		inline constexpr uint32_t kAppFsClientSize = 0x1700u;
		inline constexpr uint32_t kNusFsClientBodySelfClientOff = 0x161Cu;
		inline constexpr uint32_t kNusFsClientBodyAlignedVa = (kNusFsClientVa + 0x3Fu) & ~0x3Fu;
		inline constexpr uint32_t kNusFsClientBodySelfClientVa = kNusFsClientBodyAlignedVa + kNusFsClientBodySelfClientOff;
		inline constexpr uint32_t kAppStreamBounceBufVa = 0x10576BC0u;
		inline constexpr uint32_t kAppStreamFilePoolVa = 0x10576C00u;
		inline constexpr uint32_t kAppStreamFilePoolSlots = 4u;
		inline constexpr uint32_t kAppStreamFilePoolSlotStride = 8u;
		inline constexpr uint32_t kAppStreamHandleStructSize = 0xA88u;
		inline constexpr uint32_t kAppStreamHandleFdOff = 0xA80u;
		inline constexpr uint32_t kAppStreamHandleClientPtrOff = 0xA84u;

		// Static audio-only intervals (0x10491C80 stops strictly before gameplay global 0x10491CF8).
		// Shared FSClient[0] (0x1056E488) is intentionally NOT excluded so tracked Core 1 FSCmdBlocks
		// roll back consistently with FSClient[0]->fsCmdQueue while StreamFs runs isolated on 0x1057BA28.
		inline constexpr std::array<std::pair<uint32_t, uint32_t>, 4> kStaticExcludedSpans = {{
			{ 0x10446600u, 0x10446C00u },
			{ 0x104913C0u, 0x10491C80u },
			{ kAppStreamBounceBufVa, kAppStreamFilePoolVa + kAppStreamFilePoolSlots * kAppStreamFilePoolSlotStride },
			{ 0x1057B4C0u, 0x1057DBC0u },
		}};
	} // namespace V304

	// Splits a byte span [begin, end) into:
	//   - Full interior 4 KiB-page-aligned span [alignedBegin, alignedEnd) safe to exclude
	//     directly from RollbackCow (never touches neighboring gameplay variables on shared pages).
	//   - Sub-page head/tail edge spans to save before g_cow.Restore() and restore right after.
	inline void SplitSpanFor4KiBCow(
		uint32_t begin,
		uint32_t end,
		std::vector<std::pair<uint32_t, uint32_t>>& pageExcludedOut,
		std::vector<std::pair<uint32_t, uint32_t>>& subPagePreservedOut)
	{
		if (end <= begin)
			return;
		constexpr uint32_t kPageMask = 4095u;
		const uint64_t alignedBegin64 = (static_cast<uint64_t>(begin) + kPageMask) & ~static_cast<uint64_t>(kPageMask);
		const uint64_t alignedEnd64 = static_cast<uint64_t>(end) & ~static_cast<uint64_t>(kPageMask);
		if (alignedBegin64 < alignedEnd64)
		{
			const uint32_t a = static_cast<uint32_t>(alignedBegin64);
			const uint32_t b = static_cast<uint32_t>(alignedEnd64);
			if (begin < a)
				subPagePreservedOut.emplace_back(begin, a);
			pageExcludedOut.emplace_back(a, b);
			if (b < end)
				subPagePreservedOut.emplace_back(b, end);
		}
		else
		{
			subPagePreservedOut.emplace_back(begin, end);
		}
	}

	struct ExclusionLayout
	{
		std::vector<std::pair<uint32_t, uint32_t>> pageExcluded;
		std::vector<std::pair<uint32_t, uint32_t>> subPagePreserved;
		std::vector<std::pair<uint32_t, uint32_t>> allExcludedRam;
	};

	inline void MergeIntervals(std::vector<std::pair<uint32_t, uint32_t>>& ranges)
	{
		if (ranges.empty())
			return;
		std::sort(ranges.begin(), ranges.end());
		size_t out = 0u;
		for (size_t i = 0u; i < ranges.size(); ++i)
		{
			if (ranges[i].second <= ranges[i].first)
				continue;
			if (out > 0u && ranges[i].first <= ranges[out - 1u].second)
				ranges[out - 1u].second = std::max(ranges[out - 1u].second, ranges[i].second);
			else
				ranges[out++] = ranges[i];
		}
		ranges.resize(out);
	}

	inline std::vector<std::pair<uint32_t, uint32_t>> SubtractIntervals(
		const std::vector<std::pair<uint32_t, uint32_t>>& base,
		const std::vector<std::pair<uint32_t, uint32_t>>& cut,
		std::vector<std::pair<uint32_t, uint32_t>>* carvedOut = nullptr)
	{
		std::vector<std::pair<uint32_t, uint32_t>> result;
		result.reserve(base.size());
		for (const auto& [b0, b1] : base)
		{
			uint32_t cur = b0;
			for (const auto& [c0, c1] : cut)
			{
				if (c1 <= cur)
					continue;
				if (c0 >= b1)
					break;
				if (c0 > cur)
					result.emplace_back(cur, c0);
				if (carvedOut)
				{
					const uint32_t ov0 = std::max(cur, c0);
					const uint32_t ov1 = std::min(b1, c1);
					if (ov1 > ov0)
						carvedOut->emplace_back(ov0, ov1);
				}
				cur = std::max(cur, c1);
			}
			if (cur < b1)
				result.emplace_back(cur, b1);
		}
		return result;
	}

	// Build a 4 KiB-page-aligned CoW exclusion layout from raw audio spans while carving out
	// the 4 KiB pages that contain excluded OSThread_t structs so g_cow.Restore() restores
	// OSThread_t runQueue/activeThreadChain links bit-exactly before Rollback.cpp unlinks,
	// byte-restores surrounding subPagePreserved audio bytes, and relinks live OSThread_t.
	inline ExclusionLayout BuildAudioExclusionLayout(
		const std::vector<std::pair<uint32_t, uint32_t>>& rawPageExcluded,
		const std::vector<std::pair<uint32_t, uint32_t>>& rawSubPagePreserved,
		const std::vector<std::pair<uint32_t, uint32_t>>& threadStructRanges)
	{
		ExclusionLayout out{};
		out.pageExcluded = rawPageExcluded;
		out.subPagePreserved = rawSubPagePreserved;
		MergeIntervals(out.pageExcluded);
		MergeIntervals(out.subPagePreserved);

		std::vector<std::pair<uint32_t, uint32_t>> threadRanges = threadStructRanges;
		MergeIntervals(threadRanges);

		std::vector<std::pair<uint32_t, uint32_t>> threadPages;
		threadPages.reserve(threadRanges.size());
		for (const auto& [t0, t1] : threadRanges)
		{
			if (t1 <= t0)
				continue;
			const uint32_t p0 = t0 & ~4095u;
			const uint64_t p1_64 = (static_cast<uint64_t>(t1) + 4095ULL) & ~4095ULL;
			const uint32_t p1 = (p1_64 >= 0x100000000ULL) ? 0xFFFFF000u : static_cast<uint32_t>(p1_64);
			if (p1 > p0)
				threadPages.emplace_back(p0, p1);
		}
		MergeIntervals(threadPages);

		// Any pageExcluded bytes lying on a thread's 4 KiB page become subPagePreserved
		// (minus the OSThread_t struct bytes themselves, which are restored explicitly).
		std::vector<std::pair<uint32_t, uint32_t>> carved;
		out.pageExcluded = SubtractIntervals(out.pageExcluded, threadPages, &carved);
		for (const auto& r : carved)
			out.subPagePreserved.push_back(r);
		MergeIntervals(out.pageExcluded);
		MergeIntervals(out.subPagePreserved);

		// Keep subPagePreserved strictly disjoint from pageExcluded and threadRanges.
		std::vector<std::pair<uint32_t, uint32_t>> subCut = out.pageExcluded;
		for (const auto& r : threadRanges)
			subCut.push_back(r);
		MergeIntervals(subCut);
		out.subPagePreserved = SubtractIntervals(out.subPagePreserved, subCut);

		out.allExcludedRam.reserve(out.pageExcluded.size() + out.subPagePreserved.size() + threadRanges.size());
		for (const auto& r : out.pageExcluded)
			out.allExcludedRam.push_back(r);
		for (const auto& r : out.subPagePreserved)
			out.allExcludedRam.push_back(r);
		for (const auto& r : threadRanges)
			out.allExcludedRam.push_back(r);
		MergeIntervals(out.allExcludedRam);
		return out;
	}

	inline bool IsEnvDisabled(const char* val) noexcept
	{
		if (!val || !val[0])
			return false;
		std::string s;
		for (const char* p = val; *p != '\0'; ++p)
		{
			const unsigned char c = static_cast<unsigned char>(*p);
			if (!std::isspace(c))
				s.push_back(static_cast<char>(std::tolower(c)));
		}
		return s == "0" || s == "false" || s == "off" || s == "no";
	}

	inline uint32_t SwapBe32(uint32_t v) noexcept
	{
		return ((v & 0x000000FFu) << 24u) |
		       ((v & 0x0000FF00u) << 8u) |
		       ((v & 0x00FF0000u) >> 8u) |
		       ((v & 0xFF000000u) >> 24u);
	}

	inline uint32_t ReadBe32(const uint8_t* base, uint32_t addr) noexcept
	{
		uint32_t raw = 0u;
		std::memcpy(&raw, base + addr, sizeof(raw));
		return SwapBe32(raw);
	}

	inline void WriteBe32(uint8_t* base, uint32_t addr, uint32_t val) noexcept
	{
		const uint32_t raw = SwapBe32(val);
		std::memcpy(base + addr, &raw, sizeof(raw));
	}

	inline float ReadBeFloat(const uint8_t* base, uint32_t addr) noexcept
	{
		const uint32_t bits = ReadBe32(base, addr);
		float val = 0.0f;
		std::memcpy(&val, &bits, sizeof(val));
		return val;
	}

	inline void WriteBeFloat(uint8_t* base, uint32_t addr, float val) noexcept
	{
		uint32_t bits = 0u;
		std::memcpy(&bits, &val, sizeof(bits));
		WriteBe32(base, addr, bits);
	}

	// Atomic BE32 add matching PowerPC lwarx/stwcx CAS semantics.
	inline uint32_t AtomicAddBe32(uint8_t* base, uint32_t addr, int32_t delta) noexcept
	{
		if (delta == 0)
			return ReadBe32(base, addr);
		auto* atom = reinterpret_cast<std::atomic<uint32_t>*>(base + addr);
		uint32_t raw = atom->load(std::memory_order_seq_cst);
		for (;;)
		{
			const uint32_t cur = SwapBe32(raw);
			const uint32_t next = static_cast<uint32_t>(static_cast<int32_t>(cur) + delta);
			const uint32_t nextRaw = SwapBe32(next);
			if (atom->compare_exchange_weak(raw, nextRaw, std::memory_order_seq_cst, std::memory_order_seq_cst))
				return next;
		}
	}

	// Thread-safe & cooperative-fiber-safe per-guest-thread nesting depth table
	// (avoids thread_local bleeding across Windows fibers when a guest mutex yields
	// inside CallOriginal, and synchronizes concurrent accesses when Core 2 audio
	// threads run on a dedicated parallel host scheduler thread).
	class FiberDepthTable
	{
	public:
		static constexpr size_t kCapacity = 16u;

		void Enter(uint32_t threadVa) noexcept
		{
			std::lock_guard lk(m_mtx);
			for (size_t i = 0; i < m_count; ++i)
			{
				if (m_entries[i].threadVa == threadVa)
				{
					++m_entries[i].depth;
					return;
				}
			}
			if (m_count < kCapacity)
				m_entries[m_count++] = { threadVa, 1 };
		}

		void Leave(uint32_t threadVa) noexcept
		{
			std::lock_guard lk(m_mtx);
			for (size_t i = 0; i < m_count; ++i)
			{
				if (m_entries[i].threadVa == threadVa)
				{
					if (m_entries[i].depth > 1)
					{
						--m_entries[i].depth;
					}
					else
					{
						m_entries[i] = m_entries[--m_count];
					}
					return;
				}
			}
		}

		int Depth(uint32_t threadVa) const noexcept
		{
			std::lock_guard lk(m_mtx);
			for (size_t i = 0; i < m_count; ++i)
			{
				if (m_entries[i].threadVa == threadVa)
					return m_entries[i].depth;
			}
			return 0;
		}

		void Clear() noexcept
		{
			std::lock_guard lk(m_mtx);
			m_count = 0;
		}

	private:
		struct Entry
		{
			uint32_t threadVa = 0u;
			int depth = 0;
		};
		mutable std::mutex m_mtx;
		std::array<Entry, kCapacity> m_entries{};
		size_t m_count = 0;
	};

	struct PlayCallArgs
	{
		uint32_t bankHandle = 0u;
		uint32_t soundId = 0u;
		uint32_t paramsHandle = 0u;
		uint32_t outHandle = 0u;
		uint32_t outHandleGprIndex = 5u;
	};

	inline constexpr uint32_t PlayOutHandleGprIndex(bool isPlayEx) noexcept
	{
		return isPlayEx ? 6u : 5u;
	}

	// Verified USA v304 cross_f.rpx PPC register ABI:
	//   nusc::Bank::Play   (0x03672300): r3=bank_handle, r4=sound_id, r5=out_handle
	//   nusc::Bank::PlayEx (0x036723E8): r3=bank_handle, r4=sound_id, r5=params_handle, r6=out_handle
	inline constexpr PlayCallArgs DecodePlayCallArgs(const uint32_t* gpr, bool isPlayEx) noexcept
	{
		const uint32_t outIdx = PlayOutHandleGprIndex(isPlayEx);
		return PlayCallArgs{
			gpr[3],
			gpr[4],
			isPlayEx ? gpr[5] : 0u,
			gpr[outIdx],
			outIdx,
		};
	}

	// Initializes a 16-byte temporary nusc::SoundHandle (magic at +8 required by 0x03673424/0x03673234,
	// released flag byte at +12 zeroed).
	inline void PrepareTempSoundHandle(uint8_t* base, uint32_t scratchVa,
	                                   uint32_t objPtr = 0u, uint32_t sessionGen = 0u) noexcept
	{
		WriteBe32(base, scratchVa + 0u, objPtr);
		WriteBe32(base, scratchVa + 4u, sessionGen);
		WriteBe32(base, scratchVa + 8u, V304::kNusHandleMagic);
		WriteBe32(base, scratchVa + 12u, 0u);
	}

	enum class StopAction : uint8_t
	{
		AllowImmediate = 0,
		Suppress = 1,
		DeferUntilConfirm = 2,
	};

	enum class VolFadeAction : uint8_t
	{
		AllowImmediate = 0,
		DeferSilentUntilConfirm = 1,
	};

	struct PendingStopCmd
	{
		uint32_t objPtr = 0u;
		uint32_t fadeMs = 0u;
		bool isKeyOff = false;
		bool isBankHandle = false;
		bool isDeferredBgm = false;
		bool isPause = false;
		uint32_t handleVa = 0u;
	};

	struct PendingVolCmd
	{
		uint32_t objPtr = 0u;
		float targetDb = 0.0f;
		uint32_t fadeMs = 0u;
		bool isRestore = false;
	};

	inline constexpr int32_t kBgmStreamRollbackWindowFrames = 8;

	struct Stats
	{
		bool hooksArmed = false;
		uint32_t heapBase = 0u;
		uint32_t heapSize = 0u;
		uint32_t bnfaThreadVa = 0u;
		uint64_t playsRecorded = 0u;
		uint64_t reattachedSfx = 0u;
		uint64_t newResimSfx = 0u;
		uint64_t stoppedSfx = 0u;
		uint64_t suppressedStops = 0u;
		uint64_t bgmPreserved = 0u;
		uint64_t bgmStopsDeferred = 0u;
		uint64_t bgmStopsCancelledOnRollback = 0u;
		uint64_t bgmStopsCancelledOnKeyOn = 0u;
		uint64_t bgmKeyOnSuppressed = 0u;
		uint64_t bgmStopsExecuted = 0u;
		uint64_t bgmVolFadesDeferred = 0u;
		uint64_t bgmVolFadesCancelledOnRollback = 0u;
		uint64_t bgmVolRestoredOnRollback = 0u;
		uint64_t bgmVolFadesExecuted = 0u;
		uint64_t bgmLoopWrapGuarded = 0u;
		uint64_t bgmBankUnloadsDeferred = 0u;
		uint64_t bgmBankUnloadsCancelledOnRollback = 0u;
		uint64_t bgmBankUnloadsExecuted = 0u;
		uint64_t bankUnloadsFlushed = 0u;
		uint64_t pinsAcquired = 0u;
		uint64_t pinsReleased = 0u;
		uint64_t pinsActive = 0u;
		uint64_t refcountRollbacks = 0u;
		uint64_t bindOps = 0u;
		uint64_t releaseOps = 0u;
	};

	struct PlayDecision
	{
		bool skipTracking = false;
		bool observeExcludedBgm = false;
		bool matchedExisting = false;
		bool bankValid = false;
		bool isBgm = false;
		uint32_t matchedObj = 0u;
		uint32_t bankObj = 0u;
		uint32_t sessionGen = 0u;
	};

	// Pure, host-independent core for Smash 4 USA v304 rollback-free NUSound2 audio.
	class Core
	{
	public:
		using MemValidFn = bool (*)(uint32_t addr, uint32_t size, void* user) noexcept;
		using WritePrepFn = void (*)(uint32_t addr, uint32_t size, void* user) noexcept;

		void SetWritePrep(WritePrepFn fn, void* user = nullptr) noexcept
		{
			std::lock_guard lk(m_mtx);
			m_writePrep = fn;
			m_writePrepUser = user;
		}

		struct SoundEntry
		{
			uint32_t bankObj = 0u;
			uint32_t soundId = 0u;
			uint32_t objPtr = 0u;
			bool isBgm = false;
			bool matched = false;
		};

		struct BgmStreamEntry
		{
			uint32_t bgmStreamVa = 0u;
			uint32_t arg4Hash = 0u;
			uint32_t arg5 = 0u;
			uint32_t arg6 = 0u;
			uint32_t objPtr = 0u;
			uint32_t supersededObj = 0u;
			bool supersededStoppedImmediate = false;
			bool matched = false;
			std::array<uint8_t, V304::kAppBgmStreamStructSize> structBytes{};
		};

		struct RescuedBgmStream
		{
			uint32_t objPtr = 0u;
			uint32_t supersededObj = 0u;
			uint32_t arg4Hash = 0u;
			uint32_t arg5 = 0u;
			uint32_t arg6 = 0u;
			std::array<uint8_t, V304::kAppBgmStreamStructSize> structBytes{};
		};

		void SetHooksVerified(bool verified) noexcept
		{
			std::lock_guard lk(m_mtx);
			m_hooksVerified = verified;
		}

		bool AreHooksVerified() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_hooksVerified;
		}

		bool IsActiveFast() const noexcept
		{
			return m_activeAtomic.load(std::memory_order_acquire);
		}

		bool HasPostMatchPendingFast() const noexcept
		{
			return m_hasPostMatchPendingAtomic.load(std::memory_order_acquire);
		}

		void Reset() noexcept
		{
			std::lock_guard lk(m_mtx);
			ClearTrackingLocked(nullptr, nullptr, nullptr, false);
			m_active = false;
			m_inFrame = false;
			m_matchEndConfirmed = false;
			m_curFrame = 0;
			m_lastConfirmedFrame = -1;
			m_curIsResim = false;
			m_hooksVerified = false;
			m_sessionGen = 0u;
			m_sessionGenObserved = 0u;
			m_bgmMgrVa = 0u;
			m_observedBgmStreamVa = 0u;
			m_sessionBgmBanks.clear();
			m_sessionBgmObjs.clear();
			m_heapBase = 0u;
			m_heapEnd = 0u;
			m_bnfaThreadVa = 0u;
			m_exclCount = 0u;
			m_excludedThreadsCount = 0u;
			m_pendingStops.clear();
			m_pendingVolCmds.clear();
			m_pendingBankUnloads.clear();
			m_redirectedStreamHandles.clear();
			m_loopGuard = BgmLoopGuard{};
			m_postMatchPendingStops.clear();
			m_postMatchPendingBankUnloads.clear();
			m_postMatchSessionGen = 0u;
			m_postMatchHeapBase = 0u;
			m_postMatchHeapEnd = 0u;
			m_postMatchPinRefs.clear();
			m_postMatchPinSessionGen = 0u;
			m_postMatchPinHeapBase = 0u;
			m_postMatchPinHeapEnd = 0u;
			m_stats = Stats{};
			m_activeAtomic.store(false, std::memory_order_release);
			m_hasPostMatchPendingAtomic.store(false, std::memory_order_release);
		}

		// Captures live BGM banks and active BGM handles from app::Bgm* (safe both before
		// BeginMatch during stage loading and mid-match).
		void ObserveBgmManager(const uint8_t* base, MemValidFn memValid, void* user,
		                       uint32_t bgmMgrVa) noexcept
		{
			if (!base || bgmMgrVa == 0u)
				return;
			std::lock_guard lk(m_mtx);
			uint32_t sgen = 0u;
			uint32_t heapBase = 0u;
			uint32_t heapEnd = 0u;
			if (!ReadNusHeapWindowLocked(base, memValid, user, sgen, heapBase, heapEnd))
				return;
			SyncObservedSessionGenLocked(sgen);
			m_bgmMgrVa = bgmMgrVa;
			ScanBgmManagerLocked(base, memValid, user, bgmMgrVa, sgen, heapBase, heapEnd);
		}

		// Discovers the active BGM stream handle via the USA v304 app::BgmPlayer singleton
		// (0x102F7050 -> holder -> bgmPlayer + 0x10 = BgmStream -> +0x08 = nusc::SoundHandle).
		void ObserveBgmPlayerSingleton(const uint8_t* base, MemValidFn memValid, void* user) noexcept
		{
			if (!base)
				return;
			std::lock_guard lk(m_mtx);
			uint32_t sgen = 0u;
			uint32_t heapBase = 0u;
			uint32_t heapEnd = 0u;
			if (!ReadNusHeapWindowLocked(base, memValid, user, sgen, heapBase, heapEnd))
				return;
			SyncObservedSessionGenLocked(sgen);
			ScanBgmPlayerSingletonLocked(base, memValid, user, sgen, heapBase, heapEnd);
		}

		// Copies the active raw excluded audio RAM spans [begin, end) into caller-provided
		// stack storage with zero heap allocation so coreinit_IPC can strictly validate every
		// pointer/buffer range (FSClient_t, FSCmdBlock_t, ioMsgQueue, ioctlvVec[1] dest).
		size_t CopyExcludedRawSpans(std::pair<uint32_t, uint32_t>* outSpans, size_t maxSpans) const noexcept
		{
			if (!IsActiveFast() || !outSpans || maxSpans == 0u)
				return 0u;
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return 0u;
			const size_t n = (m_exclCount < maxSpans) ? m_exclCount : maxSpans;
			for (size_t i = 0u; i < n; ++i)
				outSpans[i] = { m_exclBegin[i], m_exclEnd[i] };
			return n;
		}

		// Returns true iff [va, va + max(size, 1)) lies strictly inside one excluded audio RAM span.
		bool IsExcludedAudioRamRange(uint32_t va, uint32_t size) const noexcept
		{
			if (!IsActiveFast() || va == 0u)
				return false;
			const uint64_t effectiveSize = (size > 0u) ? static_cast<uint64_t>(size) : 1ULL;
			const uint64_t end64 = static_cast<uint64_t>(va) + effectiveSize;
			if (end64 > 0x100000000ULL)
				return false;
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return false;
			return InExcludedRamRangeLocked(va, end64);
		}

		// Records a live BGM SoundHandle's object pointer (safe pre-match, mid-match, and from
		// excluded audio threads).
		void ObserveBgmSoundHandle(const uint8_t* base, MemValidFn memValid, void* user,
		                           uint32_t soundHandleVa) noexcept
		{
			if (!base || soundHandleVa == 0u)
				return;
			std::lock_guard lk(m_mtx);
			uint32_t sgen = 0u;
			uint32_t heapBase = 0u;
			uint32_t heapEnd = 0u;
			if (!ReadNusHeapWindowLocked(base, memValid, user, sgen, heapBase, heapEnd))
				return;
			SyncObservedSessionGenLocked(sgen);
			if (!CheckMem(memValid, user, soundHandleVa, 12u))
				return;
			const uint32_t obj = ReadBe32(base, soundHandleVa + 0u);
			const uint32_t hgen = ReadBe32(base, soundHandleVa + 4u);
			const uint32_t hmagic = ReadBe32(base, soundHandleVa + 8u);
			if (hgen == sgen && hmagic == V304::kNusHandleMagic &&
			    AddrInHeapRange(obj, heapBase, heapEnd))
			{
				RecordBgmObjLocked(base, obj, heapBase, heapEnd);
			}
		}

		// Records BGM bank + voice started inside app::Bgm::Play before BeginMatch arms rollback.
		void ObservePreMatchBgmPlay(const uint8_t* base, MemValidFn memValid, void* user,
		                            uint32_t bankHandleVa, uint32_t outHandleVa) noexcept
		{
			if (!base)
				return;
			std::lock_guard lk(m_mtx);
			uint32_t sgen = 0u;
			uint32_t heapBase = 0u;
			uint32_t heapEnd = 0u;
			if (!ReadNusHeapWindowLocked(base, memValid, user, sgen, heapBase, heapEnd))
				return;
			SyncObservedSessionGenLocked(sgen);
			if (bankHandleVa != 0u && CheckMem(memValid, user, bankHandleVa, 12u))
			{
				const uint32_t bankObj = ReadBe32(base, bankHandleVa + 0u);
				const uint32_t bgen = ReadBe32(base, bankHandleVa + 4u);
				if (bgen == sgen && AddrInHeapRange(bankObj, heapBase, heapEnd))
				{
					m_sessionBgmBanks.insert(bankObj);
					if (m_active && sgen == m_sessionGen)
						m_bgmBanks.insert(bankObj);
				}
			}
			if (outHandleVa != 0u && CheckMem(memValid, user, outHandleVa, 12u))
			{
				const uint32_t obj = ReadBe32(base, outHandleVa + 0u);
				const uint32_t hgen = ReadBe32(base, outHandleVa + 4u);
				const uint32_t hmagic = ReadBe32(base, outHandleVa + 8u);
				if (hgen == sgen && hmagic == V304::kNusHandleMagic &&
				    AddrInHeapRange(obj, heapBase, heapEnd))
				{
					RecordBgmObjLocked(base, obj, heapBase, heapEnd);
					if (bankHandleVa != 0u && CheckMem(memValid, user, bankHandleVa, 12u))
					{
						const uint32_t bankObj = ReadBe32(base, bankHandleVa + 0u);
						const uint32_t bgen = ReadBe32(base, bankHandleVa + 4u);
						if (bgen == sgen && AddrInHeapRange(bankObj, heapBase, heapEnd))
							m_objToBank[obj] = bankObj;
					}
				}
			}
		}

		bool BeginMatch(uint8_t* base, MemValidFn memValid, void* user,
		                bool gameplayMode, bool fullRamVerify,
		                bool envEnabled = true, uint32_t axIstThreadVa = 0u) noexcept
		{
			std::lock_guard lk(m_mtx);
			ClearTrackingLocked(base, memValid, user, m_active && NusGenValidLocked(base, memValid, user));
			ReleaseAllPostMatchPinsLocked(base, memValid, user);
			m_active = false;
			m_inFrame = false;
			m_matchEndConfirmed = false;
			m_lastConfirmedFrame = -1;
			m_pendingStops.clear();
			m_pendingVolCmds.clear();
			m_pendingBankUnloads.clear();
			m_redirectedStreamHandles.clear();
			m_loopGuard = BgmLoopGuard{};
			m_postMatchPendingStops.clear();
			m_postMatchPendingBankUnloads.clear();
			m_postMatchSessionGen = 0u;
			m_postMatchHeapBase = 0u;
			m_postMatchHeapEnd = 0u;
			m_stats = Stats{};
			m_excludedThreadsCount = 0u;
			m_activeAtomic.store(false, std::memory_order_release);
			m_hasPostMatchPendingAtomic.store(false, std::memory_order_release);

			if (!gameplayMode || fullRamVerify || !envEnabled || !m_hooksVerified || !base)
				return false;
			if (!CheckMem(memValid, user, V304::kNusSessionGenVa, 4u) ||
			    !CheckMem(memValid, user, V304::kNusHeapBaseVa, 8u) ||
			    !CheckMem(memValid, user, V304::kNusInitializedVa, 1u) ||
			    !CheckMem(memValid, user, V304::kNusBnfaPtrVa, 4u))
				return false;
			if (base[V304::kNusInitializedVa] == 0u)
				return false;

			const uint32_t heapBase = ReadBe32(base, V304::kNusHeapBaseVa);
			const uint32_t heapSize = ReadBe32(base, V304::kNusHeapSizeVa);
			const uint32_t sgen = ReadBe32(base, V304::kNusSessionGenVa);
			if (heapBase == 0u || heapSize < 4096u || !CheckMem(memValid, user, heapBase, heapSize))
				return false;

			m_sessionGen = sgen;
			m_heapBase = heapBase;
			m_heapEnd = heapBase + heapSize;
			SyncObservedSessionGenLocked(sgen);
			m_exclCount = 0u;
			auto appendExcludedSpan = [&](uint32_t beginVa, uint32_t endVa) noexcept {
				if (endVa <= beginVa || m_exclCount >= kMaxExcludedRawSpans)
					return;
				for (size_t i = 0u; i < m_exclCount; ++i)
				{
					if (m_exclBegin[i] == beginVa && m_exclEnd[i] == endVa)
						return;
				}
				m_exclBegin[m_exclCount] = beginVa;
				m_exclEnd[m_exclCount] = endVa;
				++m_exclCount;
			};
			for (const auto& [b, e] : V304::kStaticExcludedSpans)
				appendExcludedSpan(b, e);
			appendExcludedSpan(m_heapBase, m_heapEnd);
			// Discover Smash 4's 4 pre-allocated app::StreamFsHandle heap structs (0xA88 B each)
			// from g_streamFilePool[0..3] at 0x10576C00 so BnfaThread's FSCmdBlock_t + fd stay
			// excluded from RollbackCow AND pass IsVerifiedExcludedAudioFsaRequest() (#400).
			// Redirect StreamFsHandle+0xA84 from shared FSClient[0] (0x1056E488) onto NUSound2's
			// dedicated excluded FSClient_t (kNusFsClientVa = 0x1057BA28) whenever initialized so
			// tracked Core 1 FSClient[0] operations can never wedge StreamFs across rollbacks.
			const bool nusFsClientReady =
				CheckMem(memValid, user, V304::kNusFsClientBodySelfClientVa, 4u) &&
				(ReadBe32(base, V304::kNusFsClientBodySelfClientVa) == V304::kNusFsClientVa);
			constexpr uint32_t kPoolBytes = V304::kAppStreamFilePoolSlots * V304::kAppStreamFilePoolSlotStride;
			if (CheckMem(memValid, user, V304::kAppStreamFilePoolVa, kPoolBytes))
			{
				for (uint32_t i = 0u; i < V304::kAppStreamFilePoolSlots; ++i)
				{
					const uint32_t handleObj = ReadBe32(
						base, V304::kAppStreamFilePoolVa + i * V304::kAppStreamFilePoolSlotStride);
					if (handleObj == 0u ||
					    static_cast<uint64_t>(handleObj) + V304::kAppStreamHandleStructSize > UINT32_MAX ||
					    !CheckMem(memValid, user, handleObj, V304::kAppStreamHandleStructSize))
					{
						continue;
					}
					const uint32_t curClientVa = ReadBe32(base, handleObj + V304::kAppStreamHandleClientPtrOff);
					if (curClientVa == V304::kAppFsClient0Va || curClientVa == V304::kNusFsClientVa)
					{
						if (nusFsClientReady && curClientVa == V304::kAppFsClient0Va)
						{
							if (m_writePrep)
								m_writePrep(handleObj + V304::kAppStreamHandleClientPtrOff, 4u, m_writePrepUser);
							WriteBe32(base, handleObj + V304::kAppStreamHandleClientPtrOff, V304::kNusFsClientVa);
							m_redirectedStreamHandles.push_back(handleObj);
						}
						appendExcludedSpan(handleObj, handleObj + V304::kAppStreamHandleStructSize);
					}
				}
			}

			m_excludedThreads[m_excludedThreadsCount++] = V304::kNusDeviceThreadVa;
			if (axIstThreadVa != 0u)
				m_excludedThreads[m_excludedThreadsCount++] = axIstThreadVa;

			m_bnfaThreadVa = 0u;
			const uint32_t bnfa = ReadBe32(base, V304::kNusBnfaPtrVa);
			if (bnfa != 0u)
			{
				const uint64_t thr64 = static_cast<uint64_t>(bnfa) + V304::kNusBnfaThreadOff;
				if (thr64 <= UINT32_MAX && CheckMem(memValid, user, static_cast<uint32_t>(thr64), 0x6A0u))
				{
					m_bnfaThreadVa = static_cast<uint32_t>(thr64);
					m_excludedThreads[m_excludedThreadsCount++] = m_bnfaThreadVa;
				}
			}

			// Seed active match BGM sets from session-persistent pre-match observations and live app::Bgm*.
			PruneDeadSessionBgmLocked(base, m_heapBase, m_heapEnd);
			m_bgmBanks = m_sessionBgmBanks;
			m_bgmObjs = m_sessionBgmObjs;
			if (m_bgmMgrVa != 0u)
				ScanBgmManagerLocked(base, memValid, user, m_bgmMgrVa, sgen, m_heapBase, m_heapEnd);
			ScanBgmPlayerSingletonLocked(base, memValid, user, sgen, m_heapBase, m_heapEnd);

			m_stats.hooksArmed = true;
			m_stats.heapBase = heapBase;
			m_stats.heapSize = heapSize;
			m_stats.bnfaThreadVa = m_bnfaThreadVa;
			m_active = true;
			m_activeAtomic.store(true, std::memory_order_release);
			return true;
		}

		void CollectExcludedRamSpans(
			std::vector<std::pair<uint32_t, uint32_t>>& pageExcludedOut,
			std::vector<std::pair<uint32_t, uint32_t>>& subPagePreservedOut) const
		{
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return;
			for (size_t i = 0u; i < m_exclCount; ++i)
				SplitSpanFor4KiBCow(m_exclBegin[i], m_exclEnd[i], pageExcludedOut, subPagePreservedOut);
		}

		void CollectExcludedThreads(std::vector<uint32_t>& out) const
		{
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return;
			for (size_t i = 0; i < m_excludedThreadsCount; ++i)
			{
				if (m_excludedThreads[i] != 0u)
					out.push_back(m_excludedThreads[i]);
			}
		}

		void BeforeRestore(uint8_t* base, MemValidFn memValid, void* user, int32_t targetFrame) noexcept
		{
			if (!IsActiveFast())
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return;
			if (!NusGenValidLocked(base, memValid, user))
			{
				ClearTrackingLocked(base, memValid, user, false);
				return;
			}

			// Undo speculative external-handle refcount deltas for discarded frames F >= targetFrame.
			// Aggregate per-object net delta and pin release count across ALL discarded frames first,
			// then apply ONE single atomic add per object so multi-frame sequences (e.g. F:+1, F+1:-2
			// from R_live=1) NEVER transiently dip obj+0x18 to 0 and race NusDeviceThread GC (0x03675B30).
			struct AggregatedDeltaRollback
			{
				int64_t totalDelta = 0;
				uint32_t pinReleases = 0u;
			};
			std::unordered_map<uint32_t, AggregatedDeltaRollback> aggDeltas;
			for (auto it = m_deltas.lower_bound(targetFrame); it != m_deltas.end();)
			{
				for (const auto& [obj, d] : it->second)
				{
					auto& agg = aggDeltas[obj];
					agg.totalDelta += static_cast<int64_t>(d);
					++agg.pinReleases;
					if (d != 0 && InHeapLocked(obj))
						++m_stats.refcountRollbacks;
				}
				it = m_deltas.erase(it);
			}
			for (const auto& [obj, agg] : aggDeltas)
			{
				ReleasePinRefsAndApplyDeltaLocked(
					base, obj, agg.pinReleases, static_cast<int32_t>(-agg.totalDelta), true);
			}

			// Keep history entries pinned with matched=false so resimulation re-attaches or stops them.
			for (auto it = m_history.lower_bound(targetFrame); it != m_history.end(); ++it)
			{
				for (SoundEntry& e : it->second)
					e.matched = false;
			}
			for (auto it = m_bgmStreamHistory.lower_bound(targetFrame); it != m_bgmStreamHistory.end(); ++it)
			{
				for (BgmStreamEntry& e : it->second)
					e.matched = false;
			}

			// Cancel speculative BGM Stop/KeyOff commands on discarded frames so live BGM never cuts out.
			for (auto it = m_deferredBgmStops.lower_bound(targetFrame); it != m_deferredBgmStops.end();)
			{
				for (const PendingStopCmd& cmd : it->second)
				{
					ReleasePinRefLocked(base, cmd.objPtr, true);
					++m_stats.bgmStopsCancelledOnRollback;
				}
				it = m_deferredBgmStops.erase(it);
			}

			// Cancel speculative BGM bank unloads on discarded frames so live BGM banks stay loaded.
			for (auto it = m_deferredBgmBankUnloads.lower_bound(targetFrame); it != m_deferredBgmBankUnloads.end();)
			{
				m_stats.bgmBankUnloadsCancelledOnRollback += it->second.size();
				it = m_deferredBgmBankUnloads.erase(it);
			}

			// Cancel speculative deferred silent BGM fades on discarded frames so excluded BGM stays audible.
			for (auto it = m_deferredBgmVolFades.lower_bound(targetFrame); it != m_deferredBgmVolFades.end();)
			{
				for (const PendingVolCmd& cmd : it->second)
				{
					ReleasePinRefLocked(base, cmd.objPtr, true);
					++m_stats.bgmVolFadesCancelledOnRollback;
				}
				it = m_deferredBgmVolFades.erase(it);
			}

			// Restore excluded BGM stream volume for any immediate non-silent volume fade applied on
			// discarded frames (earliest baseline per SoundObj wins; pin transfers into m_pendingVolCmds).
			std::unordered_set<uint32_t> restoredVolObjs;
			for (auto it = m_speculativeBgmVolBaselines.lower_bound(targetFrame); it != m_speculativeBgmVolBaselines.end();)
			{
				for (const SpeculativeVolBaseline& b : it->second)
				{
					if (restoredVolObjs.insert(b.objPtr).second)
					{
						size_t keep = 0u;
						for (size_t i = 0u; i < m_pendingVolCmds.size(); ++i)
						{
							if (m_pendingVolCmds[i].objPtr == b.objPtr && !m_pendingVolCmds[i].isRestore)
								ReleasePinRefLocked(base, m_pendingVolCmds[i].objPtr, true);
							else
								m_pendingVolCmds[keep++] = m_pendingVolCmds[i];
						}
						m_pendingVolCmds.resize(keep);
						m_pendingVolCmds.push_back(PendingVolCmd{ b.objPtr, b.prevTotalDb, 0u, true });
						++m_stats.bgmVolRestoredOnRollback;
					}
					else
					{
						ReleasePinRefLocked(base, b.objPtr, true);
					}
				}
				it = m_speculativeBgmVolBaselines.erase(it);
			}

			m_inFrame = false;
		}

		void BeginFrame(int32_t frame, bool isResim) noexcept
		{
			if (!IsActiveFast())
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return;
			m_curFrame = frame;
			m_curIsResim = isResim;
			m_inFrame = true;
		}

		// Marks end of frame; whenever this frame has unmatched speculative entries
		// (e.g. resimulation or 1-frame rollback where isResim=false), moves unmatched
		// non-BGM entries into pending_stops while keeping their pin_refs held until
		// guest Stop completes (#154/#159).
		void EndFrame(uint8_t* base, MemValidFn memValid, void* user, int32_t frame, bool isResim) noexcept
		{
			if (!IsActiveFast())
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return;
			m_inFrame = false;
			const auto hit = m_history.find(frame);
			if (hit == m_history.end())
				return;
			auto& vec = hit->second;
			bool hasUnmatched = false;
			for (const SoundEntry& e : vec)
			{
				if (!e.matched)
				{
					hasUnmatched = true;
					break;
				}
			}
			if (!isResim && !hasUnmatched)
				return;
			if (!NusGenValidLocked(base, memValid, user))
			{
				ClearTrackingLocked(base, memValid, user, false);
				return;
			}

			size_t keep = 0u;
			for (size_t i = 0; i < vec.size(); ++i)
			{
				if (vec[i].matched)
				{
					vec[keep++] = vec[i];
				}
				else if (vec[i].isBgm || IsKnownBgmObjLocked(vec[i].objPtr) || IsKnownBgmBankLocked(vec[i].bankObj))
				{
					// Never stop an unmatched BGM stream during resimulation.
					++m_stats.bgmPreserved;
					vec[i].isBgm = true;
					vec[i].matched = true;
					vec[keep++] = vec[i];
				}
				else
				{
					m_pendingStops.push_back(PendingStopCmd{ vec[i].objPtr, 0u, false, false, false });
					++m_stats.stoppedSfx;
				}
			}
			vec.resize(keep);
			if (vec.empty())
				m_history.erase(hit);
		}

		bool TakePendingStopCmds(std::vector<PendingStopCmd>& outCmds, uint32_t& outSessionGen) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (m_pendingStops.empty())
				return false;
			outCmds.swap(m_pendingStops);
			outSessionGen = m_sessionGen;
			return true;
		}

		bool TakePendingStops(std::vector<uint32_t>& outObjs, uint32_t& outSessionGen) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (m_pendingStops.empty())
				return false;
			outObjs.clear();
			outObjs.reserve(m_pendingStops.size());
			for (const PendingStopCmd& cmd : m_pendingStops)
				outObjs.push_back(cmd.objPtr);
			m_pendingStops.clear();
			outSessionGen = m_sessionGen;
			return true;
		}

		bool TakePendingBankUnloads(std::vector<uint32_t>& outBankImpls) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (m_pendingBankUnloads.empty())
				return false;
			outBankImpls.swap(m_pendingBankUnloads);
			return true;
		}

		bool TakePendingVolCmds(std::vector<PendingVolCmd>& outCmds, uint32_t& outSessionGen) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (m_pendingVolCmds.empty())
				return false;
			outCmds.swap(m_pendingVolCmds);
			outSessionGen = m_sessionGen;
			return true;
		}

		void ReleaseVolCmdPins(uint8_t* base, MemValidFn memValid, void* user,
		                       const std::vector<PendingVolCmd>& cmds) noexcept
		{
			if (cmds.empty())
				return;
			std::lock_guard lk(m_mtx);
			const bool genOk = NusGenValidLocked(base, memValid, user);
			for (const PendingVolCmd& cmd : cmds)
				ReleasePinRefLocked(base, cmd.objPtr, genOk);
		}

		void ReleaseStoppedPins(uint8_t* base, MemValidFn memValid, void* user,
		                        const std::vector<uint32_t>& stoppedObjs) noexcept
		{
			if (stoppedObjs.empty())
				return;
			std::lock_guard lk(m_mtx);
			const bool genOk = NusGenValidLocked(base, memValid, user);
			for (uint32_t obj : stoppedObjs)
			{
				m_bgmKeyOnObjs.erase(obj);
				ReleasePinRefLocked(base, obj, genOk);
			}
		}

		void ReleaseStoppedCmdPins(uint8_t* base, MemValidFn memValid, void* user,
		                           const std::vector<PendingStopCmd>& stoppedCmds) noexcept
		{
			if (stoppedCmds.empty())
				return;
			std::lock_guard lk(m_mtx);
			const bool genOk = NusGenValidLocked(base, memValid, user);
			for (const PendingStopCmd& cmd : stoppedCmds)
			{
				if (!cmd.isPause)
					m_bgmKeyOnObjs.erase(cmd.objPtr);
				ReleasePinRefLocked(base, cmd.objPtr, genOk);
			}
		}

		void ConfirmFrame(uint8_t* base, MemValidFn memValid, void* user, int32_t confirmedFrame) noexcept
		{
			if (!IsActiveFast())
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return;
			if (!NusGenValidLocked(base, memValid, user))
			{
				ClearTrackingLocked(base, memValid, user, false);
				return;
			}
			if (confirmedFrame > m_lastConfirmedFrame)
				m_lastConfirmedFrame = confirmedFrame;

			for (auto it = m_deltas.begin(); it != m_deltas.end() && it->first <= confirmedFrame;)
			{
				for (const auto& [obj, d] : it->second)
				{
					(void)d;
					ReleasePinRefLocked(base, obj, true);
				}
				it = m_deltas.erase(it);
			}

			// Rescue any unmatched speculative app::BgmStream::Play entry whose immediate Stop(oldObj, 0)
			// already killed oldObj in excluded NUSound2 RAM: run BEFORE releasing m_history pins so
			// newObj's pin count never dips to 0 (preventing rollback double-kill silence).
			for (auto it = m_bgmStreamHistory.begin(); it != m_bgmStreamHistory.end() && it->first <= confirmedFrame;)
			{
				for (const BgmStreamEntry& e : it->second)
				{
					if (!e.matched && e.supersededStoppedImmediate &&
					    e.supersededObj != 0u && e.supersededObj != e.objPtr &&
					    InHeapLocked(e.objPtr) &&
					    ReadBe32(base, e.objPtr + V304::kNusObjRefCountOff) > 0u)
					{
						auto rit = m_rescuedBgmStreams.find(e.bgmStreamVa);
						if (rit != m_rescuedBgmStreams.end())
						{
							if (rit->second.objPtr != e.objPtr)
							{
								// Transfer previous rescued stream's 1 rescue pin into m_pendingStops so it stops cleanly
								// (or release its pin if a stop already executed on it).
								const auto oldSmIt = m_stoppedMask.find(rit->second.objPtr);
								if (oldSmIt != m_stoppedMask.end() && (oldSmIt->second & 1u) != 0u)
								{
									ReleasePinRefLocked(base, rit->second.objPtr, true);
								}
								else
								{
									m_stoppedMask[rit->second.objPtr] |= 1u;
									m_pendingStops.push_back(PendingStopCmd{ rit->second.objPtr, 0u, false, false, true, false, 0u });
									++m_stats.bgmStopsExecuted;
								}
								AcquirePinRefLocked(base, e.objPtr, true);
								rit->second = RescuedBgmStream{ e.objPtr, e.supersededObj, e.arg4Hash, e.arg5, e.arg6, e.structBytes };
								++m_stats.bgmPreserved;
							}
						}
						else
						{
							AcquirePinRefLocked(base, e.objPtr, true);
							m_rescuedBgmStreams.emplace(
								e.bgmStreamVa,
								RescuedBgmStream{ e.objPtr, e.supersededObj, e.arg4Hash, e.arg5, e.arg6, e.structBytes });
							++m_stats.bgmPreserved;
						}
					}
				}
				it = m_bgmStreamHistory.erase(it);
			}

			for (auto it = m_history.begin(); it != m_history.end() && it->first <= confirmedFrame;)
			{
				for (const SoundEntry& e : it->second)
				{
					if (!e.matched && !e.isBgm && !IsKnownBgmObjLocked(e.objPtr) && !IsKnownBgmBankLocked(e.bankObj))
					{
						// Transfer pin ref into m_pendingStops so a rolled-back unmatched looping SFX
						// (e.g. Kirby inhale on a truncated resim burst) is always stopped (#154/#159).
						m_pendingStops.push_back(PendingStopCmd{ e.objPtr, 0u, false, false, false });
						++m_stats.stoppedSfx;
					}
					else
					{
						ReleasePinRefLocked(base, e.objPtr, true);
					}
				}
				it = m_history.erase(it);
			}

			// Promote confirmed BGM Stop/KeyOff/Pause commands and BGM bank unloads.
			PromoteDeferredBgmLocked(base, confirmedFrame);
		}

		// Collects any remaining unmatched speculative non-BGM objects AND promotes all remaining
		// deferred BGM stops & bank unloads (e.g. Suzaku Castle final-stock pinch BGM on match end)
		// into a post-match drain queue executed on the next guest tick, while releasing all match
		// pin refs so pinsActive == 0 immediately after EndMatch().
		void EndMatch(uint8_t* base, MemValidFn memValid, void* user,
		              std::vector<uint32_t>* outUnmatchedToStop = nullptr,
		              uint32_t* outSessionGen = nullptr) noexcept
		{
			std::lock_guard lk(m_mtx);
			if (!m_active)
				return;
			const bool genOk = NusGenValidLocked(base, memValid, user);
			// Promote any still-deferred BGM stops and BGM bank unloads so final-frame stage
			// music stops (e.g. pinch BGM transitioning to results/CSS) are never dropped (#238).
			if (genOk)
				PromoteDeferredBgmLocked(base, INT32_MAX);
			if (outUnmatchedToStop)
			{
				outUnmatchedToStop->clear();
				if (genOk)
				{
					for (const PendingStopCmd& cmd : m_pendingStops)
					{
						if (InHeapLocked(cmd.objPtr))
							outUnmatchedToStop->push_back(cmd.objPtr);
					}
					for (const auto& [frameIdx, vec] : m_history)
					{
						(void)frameIdx;
						for (const SoundEntry& e : vec)
						{
							if (!e.isBgm && !e.matched && InHeapLocked(e.objPtr))
							{
								outUnmatchedToStop->push_back(e.objPtr);
								++m_stats.stoppedSfx;
							}
						}
					}
				}
			}
			if (outSessionGen)
				*outSessionGen = m_sessionGen;

			// Stash promoted deferred BGM stops and bank unloads for execution on the very next
			// guest HookMainLoopSeam -> DrainPendingStops(ctx) after host-thread OnMatchEnd().
			// Keep post-match stop targets pinned (+1 refCount) until DrainPendingStops finishes
			// so NUSound2 cannot free & recycle the same heap address for CSS/Results BGM (ABA #271),
			// and NEVER enqueue sticky isPause=true into post-match stops.
			ReleaseAllPostMatchPinsLocked(base, memValid, user);
			m_postMatchPendingStops.clear();
			m_postMatchPendingBankUnloads.clear();
			m_postMatchSessionGen = 0u;
			m_postMatchHeapBase = 0u;
			m_postMatchHeapEnd = 0u;
			if (genOk)
			{
				auto enqueuePostMatchStop = [&](const PendingStopCmd& cmd) noexcept {
					if (cmd.isPause || !InHeapLocked(cmd.objPtr))
						return;
					for (const PendingStopCmd& existing : m_postMatchPendingStops)
					{
						if (existing.objPtr == cmd.objPtr && !existing.isPause &&
						    existing.isBankHandle == cmd.isBankHandle)
							return;
					}
					m_postMatchPendingStops.push_back(cmd);
					AcquirePostMatchPinLocked(base, cmd.objPtr, m_sessionGen, m_heapBase, m_heapEnd);
				};
				// Stash both deferred BGM stops and any un-drained rolled-back non-BGM SFX stops
				// (e.g. speculative countdown/GAME!/announcer voicelines) so OnMatchEnd() never drops
				// them on the floor when outUnmatchedToStop is nullptr.
				for (const PendingStopCmd& cmd : m_pendingStops)
					enqueuePostMatchStop(cmd);
				for (const auto& [frameIdx, vec] : m_history)
				{
					(void)frameIdx;
					for (const SoundEntry& e : vec)
					{
						if (!e.isBgm && !e.matched && InHeapLocked(e.objPtr) &&
						    !IsKnownBgmObjLocked(e.objPtr) && !IsKnownBgmBankLocked(e.bankObj) &&
						    !HasExecutedStopLocked(e.objPtr))
						{
							enqueuePostMatchStop(PendingStopCmd{ e.objPtr, 0u, false, false, false, false, 0u });
							if (!outUnmatchedToStop)
								++m_stats.stoppedSfx;
						}
					}
				}
				// Ensure any live rescued BGM stream still playing at match end stops cleanly on Results/CSS.
				for (const auto& [bgmVa, rescued] : m_rescuedBgmStreams)
				{
					(void)bgmVa;
					if (!InHeapLocked(rescued.objPtr))
						continue;
					const auto smIt = m_stoppedMask.find(rescued.objPtr);
					if (smIt != m_stoppedMask.end() && (smIt->second & 1u) != 0u)
						continue;
					enqueuePostMatchStop(PendingStopCmd{ rescued.objPtr, 0u, false, false, true, false, 0u });
				}
				m_postMatchPendingBankUnloads = m_pendingBankUnloads;
				if (!m_postMatchPendingStops.empty() || !m_postMatchPendingBankUnloads.empty())
				{
					m_postMatchSessionGen = m_sessionGen;
					m_postMatchHeapBase = m_heapBase;
					m_postMatchHeapEnd = m_heapEnd;
				}
			}
			m_hasPostMatchPendingAtomic.store(
				!m_postMatchPendingStops.empty() || !m_postMatchPendingBankUnloads.empty(),
				std::memory_order_release);

			m_pendingStops.clear();
			m_pendingVolCmds.clear();
			m_pendingBankUnloads.clear();
			for (uint32_t handleObj : m_redirectedStreamHandles)
			{
				if (base && CheckMem(memValid, user, handleObj + V304::kAppStreamHandleClientPtrOff, 4u) &&
				    ReadBe32(base, handleObj + V304::kAppStreamHandleClientPtrOff) == V304::kNusFsClientVa)
				{
					if (m_writePrep)
						m_writePrep(handleObj + V304::kAppStreamHandleClientPtrOff, 4u, m_writePrepUser);
					WriteBe32(base, handleObj + V304::kAppStreamHandleClientPtrOff, V304::kAppFsClient0Va);
				}
			}
			m_redirectedStreamHandles.clear();
			m_loopGuard = BgmLoopGuard{};
			ClearTrackingLocked(base, memValid, user, genOk);
			m_active = false;
			m_inFrame = false;
			m_activeAtomic.store(false, std::memory_order_release);
		}

		// Called by Rollback::RestoreBaseSnapshot() immediately after g_baseRam.Restore()
		// rewinds ALL guest RAM (including the entire NUSound2 heap) back to CSS BaseSnapshot.
		// Discards all match & post-match queues and pin refs WITHOUT writing guest RAM refcounts
		// so CSS DrainPendingStops() / next BeginMatch() never stop an innocent CSS voice or
		// underflow CSS heap refcounts (0 -> 0xFFFFFFFF at objPtr + 24).
		void OnBaseSnapshotRestored() noexcept
		{
			std::lock_guard lk(m_mtx);
			m_pendingStops.clear();
			m_pendingVolCmds.clear();
			m_pendingBankUnloads.clear();
			m_redirectedStreamHandles.clear();
			m_loopGuard = BgmLoopGuard{};
			m_postMatchPendingStops.clear();
			m_postMatchPendingBankUnloads.clear();
			m_postMatchSessionGen = 0u;
			m_postMatchHeapBase = 0u;
			m_postMatchHeapEnd = 0u;
			m_postMatchPinRefs.clear();
			m_postMatchPinSessionGen = 0u;
			m_postMatchPinHeapBase = 0u;
			m_postMatchPinHeapEnd = 0u;
			ClearTrackingLocked(nullptr, nullptr, nullptr, /*releaseGuestPins=*/false);
			m_active = false;
			m_inFrame = false;
			m_matchEndConfirmed = false;
			m_activeAtomic.store(false, std::memory_order_release);
			m_hasPostMatchPendingAtomic.store(false, std::memory_order_release);
		}

		// Drains post-match deferred BGM stops after EndMatch() once guest execution resumes,
		// filtering strictly to live, still-owned NUSound2 objects (matching sessionGen, refcount > 0,
		// valid vtable, non-pause, and live bgmStream+0x08 == cmd.objPtr when handleVa is known).
		// Keeps post-match pins alive for returned cmds until ReleasePostMatchStoppedCmdPins() runs.
		bool TakePostMatchPendingStops(uint8_t* base, MemValidFn memValid, void* user,
		                               std::vector<PendingStopCmd>& outCmds,
		                               uint32_t& outSessionGen) noexcept
		{
			outCmds.clear();
			outSessionGen = 0u;
			std::lock_guard lk(m_mtx);
			if (m_postMatchPendingStops.empty())
			{
				m_hasPostMatchPendingAtomic.store(!m_postMatchPendingBankUnloads.empty(), std::memory_order_release);
				return false;
			}
			std::vector<PendingStopCmd> raw;
			raw.swap(m_postMatchPendingStops);
			const uint32_t savedGen = m_postMatchSessionGen;
			const uint32_t savedHeapBase = m_postMatchHeapBase;
			const uint32_t savedHeapEnd = m_postMatchHeapEnd;
			if (m_postMatchPendingBankUnloads.empty())
			{
				m_postMatchSessionGen = 0u;
				m_postMatchHeapBase = 0u;
				m_postMatchHeapEnd = 0u;
			}
			m_hasPostMatchPendingAtomic.store(!m_postMatchPendingBankUnloads.empty(), std::memory_order_release);

			const bool sessionOk =
				base != nullptr && savedGen != 0u && savedHeapEnd > savedHeapBase &&
				CheckMem(memValid, user, V304::kNusSessionGenVa, 4u) &&
				ReadBe32(base, V304::kNusSessionGenVa) == savedGen;
			if (!sessionOk)
			{
				m_postMatchPinRefs.clear();
				m_postMatchPinSessionGen = 0u;
				m_postMatchPinHeapBase = 0u;
				m_postMatchPinHeapEnd = 0u;
				m_stats.pinsActive = m_pinRefs.size() + m_postMatchPinRefs.size();
				return false;
			}

			outCmds.reserve(raw.size());
			for (const PendingStopCmd& cmd : raw)
			{
				bool valid = !cmd.isPause &&
				             AddrInHeapRange(cmd.objPtr, savedHeapBase, savedHeapEnd) &&
				             CheckMem(memValid, user, cmd.objPtr, V304::kNusObjVtableOff + 4u);
				if (valid)
				{
					const uint32_t refCnt = ReadBe32(base, cmd.objPtr + V304::kNusObjRefCountOff);
					const uint32_t vtbl = ReadBe32(base, cmd.objPtr + V304::kNusObjVtableOff);
					if (refCnt == 0u || vtbl == V304::kNusObjBaseDtorVtableVa)
						valid = false;
				}
				// Verify bgmStream+0x08 (handleVa) still references cmd.objPtr so a stale stop
				// never touches a menu/CSS BGM stream that replaced the match stream (#271).
				if (valid && cmd.handleVa != 0u)
				{
					if (!CheckMem(memValid, user, cmd.handleVa, 12u) ||
					    ReadBe32(base, cmd.handleVa + 0u) != cmd.objPtr ||
					    ReadBe32(base, cmd.handleVa + 4u) != savedGen ||
					    ReadBe32(base, cmd.handleVa + 8u) != V304::kNusHandleMagic)
					{
						valid = false;
					}
				}
				if (!valid)
				{
					ReleasePostMatchPinOneLocked(base, cmd.objPtr, true, savedHeapBase, savedHeapEnd);
					continue;
				}
				outCmds.push_back(cmd);
			}
			if (outCmds.empty())
				return false;
			outSessionGen = savedGen;
			return true;
		}

		void ReleasePostMatchStoppedCmdPins(uint8_t* base, MemValidFn memValid, void* user,
		                                    const std::vector<PendingStopCmd>& stoppedCmds) noexcept
		{
			if (stoppedCmds.empty())
				return;
			std::lock_guard lk(m_mtx);
			const bool genOk =
				base != nullptr && m_postMatchPinSessionGen != 0u &&
				m_postMatchPinHeapEnd > m_postMatchPinHeapBase &&
				CheckMem(memValid, user, V304::kNusSessionGenVa, 4u) &&
				ReadBe32(base, V304::kNusSessionGenVa) == m_postMatchPinSessionGen;
			const uint32_t heapBase = m_postMatchPinHeapBase;
			const uint32_t heapEnd = m_postMatchPinHeapEnd;
			for (const PendingStopCmd& cmd : stoppedCmds)
				ReleasePostMatchPinOneLocked(base, cmd.objPtr, genOk, heapBase, heapEnd);
			if (m_postMatchPinRefs.empty())
			{
				m_postMatchPinSessionGen = 0u;
				m_postMatchPinHeapBase = 0u;
				m_postMatchPinHeapEnd = 0u;
			}
		}

		bool TakePostMatchPendingBankUnloads(std::vector<uint32_t>& outBankImpls) noexcept
		{
			outBankImpls.clear();
			std::lock_guard lk(m_mtx);
			if (m_postMatchPendingBankUnloads.empty())
			{
				m_hasPostMatchPendingAtomic.store(!m_postMatchPendingStops.empty(), std::memory_order_release);
				return false;
			}
			outBankImpls.swap(m_postMatchPendingBankUnloads);
			if (m_postMatchPendingStops.empty())
			{
				m_postMatchSessionGen = 0u;
				m_postMatchHeapBase = 0u;
				m_postMatchHeapEnd = 0u;
			}
			m_hasPostMatchPendingAtomic.store(!m_postMatchPendingStops.empty(), std::memory_order_release);
			return !outBankImpls.empty();
		}

		PlayDecision OnPlayBegin(const uint8_t* base, MemValidFn memValid, void* user,
		                         uint32_t bankHandle, uint32_t soundId,
		                         bool isPlayEx, uint32_t paramsHandle,
		                         uint32_t curThreadVa, bool isBgmContext) noexcept
		{
			PlayDecision d{};
			if (!IsActiveFast() || !base || (isPlayEx && paramsHandle == 0u))
			{
				d.skipTracking = true;
				return d;
			}
			std::lock_guard lk(m_mtx);
			if (!m_active || !NusGenValidLocked(base, memValid, user))
			{
				d.skipTracking = true;
				return d;
			}

			d.sessionGen = m_sessionGen;
			d.isBgm = isBgmContext;
			if (CheckMem(memValid, user, bankHandle, 12u))
			{
				const uint32_t bankObj = ReadBe32(base, bankHandle + 0u);
				const uint32_t bgen = ReadBe32(base, bankHandle + 4u);
				if (bgen == m_sessionGen && InHeapLocked(bankObj))
				{
					d.bankObj = bankObj;
					d.bankValid = true;
				}
			}
			if (d.bankValid && IsKnownBgmBankLocked(d.bankObj))
				d.isBgm = true;

			if (!m_inFrame || IsExcludedThreadLocked(curThreadVa))
			{
				// Never record excluded-thread or out-of-frame plays into m_history (so EndFrame
				// never stops them), but still observe BGM voices started asynchronously!
				d.skipTracking = true;
				if (d.isBgm)
				{
					if (d.bankValid)
					{
						m_bgmBanks.insert(d.bankObj);
						m_sessionBgmBanks.insert(d.bankObj);
					}
					d.observeExcludedBgm = true;
				}
				return d;
			}

			if (d.bankValid)
			{
				const auto hit = m_history.find(m_curFrame);
				if (hit != m_history.end())
				{
					for (SoundEntry& e : hit->second)
					{
						if (!e.matched && e.bankObj == d.bankObj && e.soundId == soundId)
						{
							e.matched = true;
							d.matchedExisting = true;
							d.matchedObj = e.objPtr;
							if (e.isBgm || d.isBgm)
							{
								e.isBgm = true;
								m_bgmObjs.insert(e.objPtr);
								m_sessionBgmObjs.insert(e.objPtr);
								++m_stats.bgmPreserved;
							}
							else
							{
								++m_stats.reattachedSfx;
							}
							break;
						}
					}
				}
			}
			return d;
		}

		void OnMatchResultConfirmed() noexcept
		{
			std::lock_guard lk(m_mtx);
			m_matchEndConfirmed = true;
		}

		void OnPlayAfterOrig(uint8_t* base, MemValidFn memValid, void* user,
		                     uint32_t rc, const PlayDecision& d, uint32_t soundId,
		                     uint32_t readHandle) noexcept
		{
			if (rc != 0u || !d.bankValid || readHandle == 0u || !base)
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || !NusGenValidLocked(base, memValid, user) ||
			    !CheckMem(memValid, user, readHandle, 12u))
				return;
			const uint32_t objPtr = ReadBe32(base, readHandle + 0u);
			const uint32_t hgen = ReadBe32(base, readHandle + 4u);
			if (hgen == m_sessionGen && InHeapLocked(objPtr))
			{
				AcquirePinRefLocked(base, objPtr, true);
				m_objToBank[objPtr] = d.bankObj;
				if (d.isBgm)
				{
					m_bgmBanks.insert(d.bankObj);
					m_sessionBgmBanks.insert(d.bankObj);
					RecordBgmObjLocked(base, objPtr, m_heapBase, m_heapEnd);
				}
				m_history[m_curFrame].push_back(SoundEntry{ d.bankObj, soundId, objPtr, d.isBgm, true });
				++m_stats.playsRecorded;
				if (m_curIsResim && !d.isBgm)
					++m_stats.newResimSfx;
			}
		}

		StopAction EvaluateStopOrKeyOff(uint8_t* base, MemValidFn memValid, void* user,
		                                uint32_t handle, uint32_t fadeMs,
		                                bool isKeyOff, bool isBankHandle,
		                                uint32_t curThreadVa,
		                                bool inBgmStreamPlay = false) noexcept
		{
			if (!IsActiveFast() || !base)
				return StopAction::AllowImmediate;
			const uint8_t bit = isKeyOff ? 2u : 1u;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user) || !CheckMem(memValid, user, handle, 12u))
				return StopAction::AllowImmediate;
			const uint32_t obj = ReadBe32(base, handle + 0u);
			const uint32_t hgen = ReadBe32(base, handle + 4u);
			if (hgen != m_sessionGen || !InHeapLocked(obj))
				return StopAction::AllowImmediate;

			// Inside app::BgmStream::Play (0x02A626C8 -> 0x033EFF70), Stop(oldObj, 0) MUST execute
			// immediately to release NUSound2's single BGM stream channel BEFORE nusc::Stream::Play*
			// opens the replacement track (Pinch/Hurry-Up/Sudden Death); deferring starves the new
			// stream and then stops the old stream on ConfirmFrame -> permanent silence (#290/#271).
			if (inBgmStreamPlay)
			{
				CancelDeferredBgmStopsForObjLocked(base, obj, /*onlyPause=*/false);
				m_bgmImmediateStoppedObjs.insert(obj);
				m_bgmKeyOnObjs.erase(obj);
				m_lastInBgmPlayStoppedObj = obj;
				if (m_pinRefs.find(obj) != m_pinRefs.end())
					m_stoppedMask[obj] |= bit;
				return StopAction::AllowImmediate;
			}

			// If guest is stopping/keying-off a BgmStream handle whose oldObj was already killed on
			// an earlier rolled-back BgmStream::Play and replaced by a rescued live stream, mirror
			// the stop onto the rescued stream so match-end GAME! stops the live music cleanly.
			if (!isBankHandle && !m_rescuedBgmStreams.empty())
			{
				for (const auto& [bgmVa, rescued] : m_rescuedBgmStreams)
				{
					if ((bgmVa + V304::kAppBgmStreamHandleOff == handle || rescued.supersededObj == obj) &&
					    rescued.objPtr != obj && InHeapLocked(rescued.objPtr))
					{
						const auto rSmIt = m_stoppedMask.find(rescued.objPtr);
						const bool rescuedAlreadyStopped = (rSmIt != m_stoppedMask.end() && (rSmIt->second & bit) != 0u);
						if (!rescuedAlreadyStopped)
						{
							if (m_curFrame > m_lastConfirmedFrame)
							{
								bool alreadyDeferred = false;
								for (const auto& [fIdx, vec] : m_deferredBgmStops)
								{
									if (fIdx > m_curFrame)
										break;
									for (const PendingStopCmd& existing : vec)
									{
										if (existing.objPtr == rescued.objPtr && !existing.isPause &&
										    existing.isKeyOff == isKeyOff && !existing.isBankHandle)
										{
											alreadyDeferred = true;
											break;
										}
									}
									if (alreadyDeferred)
										break;
								}
								if (!alreadyDeferred)
								{
									AcquirePinRefLocked(base, rescued.objPtr, true);
									m_deferredBgmStops[m_curFrame].push_back(
										PendingStopCmd{ rescued.objPtr, fadeMs, isKeyOff, false, true, false, 0u });
									++m_stats.bgmStopsDeferred;
								}
							}
							else
							{
								AcquirePinRefLocked(base, rescued.objPtr, true);
								m_stoppedMask[rescued.objPtr] |= bit;
								m_pendingStops.push_back(
									PendingStopCmd{ rescued.objPtr, fadeMs, isKeyOff, false, true, false, 0u });
								++m_stats.bgmStopsExecuted;
							}
						}
					}
				}
			}

			// Speculative BGM Stop/KeyOff MUST be deferred until frame confirmation so a rolled-back
			// KO / GAME / Sudden Death / pinch cue cannot permanently silence live BGM in excluded RAM.
			if (IsBgmTargetLocked(base, memValid, user, obj, isBankHandle) && m_curFrame > m_lastConfirmedFrame)
			{
				const auto smIt = m_stoppedMask.find(obj);
				if (smIt != m_stoppedMask.end() && (smIt->second & bit) != 0u)
				{
					++m_stats.suppressedStops;
					return StopAction::Suppress;
				}
				for (const auto& [fIdx, vec] : m_deferredBgmStops)
				{
					if (fIdx > m_curFrame)
						break;
					for (const PendingStopCmd& existing : vec)
					{
						if (existing.objPtr == obj && !existing.isPause && existing.isKeyOff == isKeyOff && existing.isBankHandle == isBankHandle)
							return StopAction::DeferUntilConfirm;
					}
				}
				AcquirePinRefLocked(base, obj, true);
				m_deferredBgmStops[m_curFrame].push_back(
					PendingStopCmd{ obj, fadeMs, isKeyOff, isBankHandle, true, false, isBankHandle ? 0u : handle });
				++m_stats.bgmStopsDeferred;
				return StopAction::DeferUntilConfirm;
			}

			if (m_curIsResim)
			{
				const auto it = m_stoppedMask.find(obj);
				if (it != m_stoppedMask.end() && (it->second & bit) != 0u)
				{
					++m_stats.suppressedStops;
					return StopAction::Suppress;
				}
			}
			if (m_pinRefs.find(obj) != m_pinRefs.end())
				m_stoppedMask[obj] |= bit;
			m_bgmKeyOnObjs.erase(obj);
			return StopAction::AllowImmediate;
		}

		// Evaluates nusc::SoundHandle::Pause (0x03678EA8, FourCC 'paus'):
		// - Speculative pause (pauseFlag != 0) on a known BGM handle is deferred until ConfirmFrame
		//   so rolled-back frames never leave live BGM permanently paused in excluded NUSound2 RAM.
		// - Unpause (pauseFlag == 0) cancels any pending deferred BGM pause and executes immediately.
		StopAction EvaluatePause(uint8_t* base, MemValidFn memValid, void* user,
		                         uint32_t handle, uint32_t pauseFlag,
		                         uint32_t curThreadVa,
		                         bool inBgmStreamPlay = false) noexcept
		{
			if (!IsActiveFast() || !base)
				return StopAction::AllowImmediate;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user) || !CheckMem(memValid, user, handle, 12u))
				return StopAction::AllowImmediate;
			const uint32_t obj = ReadBe32(base, handle + 0u);
			const uint32_t hgen = ReadBe32(base, handle + 4u);
			if (hgen != m_sessionGen || !InHeapLocked(obj))
				return StopAction::AllowImmediate;

			if (pauseFlag == 0u || inBgmStreamPlay)
			{
				CancelDeferredBgmStopsForObjLocked(base, obj, /*onlyPause=*/true);
				if (pauseFlag == 0u)
				{
					if (auto smIt = m_stoppedMask.find(obj); smIt != m_stoppedMask.end())
						smIt->second &= static_cast<uint8_t>(~4u);
				}
				return StopAction::AllowImmediate;
			}

			if (IsBgmTargetLocked(base, memValid, user, obj, false) && m_curFrame > m_lastConfirmedFrame)
			{
				const auto smIt = m_stoppedMask.find(obj);
				if (smIt != m_stoppedMask.end() && (smIt->second & 4u) != 0u)
				{
					++m_stats.suppressedStops;
					return StopAction::Suppress;
				}
				for (const auto& [fIdx, vec] : m_deferredBgmStops)
				{
					if (fIdx > m_curFrame)
						break;
					for (const PendingStopCmd& existing : vec)
					{
						if (existing.isPause && existing.objPtr == obj && existing.fadeMs == pauseFlag)
							return StopAction::DeferUntilConfirm;
					}
				}
				AcquirePinRefLocked(base, obj, true);
				m_deferredBgmStops[m_curFrame].push_back(PendingStopCmd{ obj, pauseFlag, false, false, true, true, handle });
				++m_stats.bgmStopsDeferred;
				return StopAction::DeferUntilConfirm;
			}
			return StopAction::AllowImmediate;
		}

		// Evaluates nusc::SoundHandle::KeyOn (0x03678C2C, FourCC 'kyon'):
		// BgmPlayer::Update (0x0311A0E4..0x0311A20C) starts delayed stage BGM by checking IsPlaying();
		// on rollback resimulation of that frame, the stream is already playing in excluded NUSound2
		// RAM, so BgmPlayer calls ForceStop (deferred into m_deferredBgmStops) followed immediately by
		// KeyOn on the same SoundObj. Cancelling any pending deferred stops/pauses for obj here prevents
		// ConfirmFrame from promoting the stale ForceStop and killing live BGM, while deduplicating
		// repeated KeyOn prevents restarting an already-playing stream (#400).
		StopAction EvaluateKeyOn(uint8_t* base, MemValidFn memValid, void* user,
		                         uint32_t handle, uint32_t curThreadVa,
		                         bool inBgmStreamPlay = false) noexcept
		{
			if (!IsActiveFast() || !base)
				return StopAction::AllowImmediate;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user) || !CheckMem(memValid, user, handle, 12u))
				return StopAction::AllowImmediate;
			const uint32_t obj = ReadBe32(base, handle + 0u);
			const uint32_t hgen = ReadBe32(base, handle + 4u);
			if (hgen != m_sessionGen || !InHeapLocked(obj))
				return StopAction::AllowImmediate;

			const bool isBgm = inBgmStreamPlay ||
			                   (m_observedBgmStreamVa != 0u && handle == m_observedBgmStreamVa + V304::kAppBgmStreamHandleOff) ||
			                   IsBgmTargetLocked(base, memValid, user, obj, /*isBankHandle=*/false);
			if (!isBgm)
				return StopAction::AllowImmediate;

			RecordBgmObjLocked(base, obj, m_heapBase, m_heapEnd);
			const size_t cancelled = CancelDeferredBgmStopsForObjLocked(base, obj, /*onlyPause=*/false);
			m_stats.bgmStopsCancelledOnKeyOn += cancelled;
			m_bgmImmediateStoppedObjs.erase(obj);
			if (auto smIt = m_stoppedMask.find(obj); smIt != m_stoppedMask.end())
				smIt->second &= static_cast<uint8_t>(~7u);

			if (m_bgmKeyOnObjs.find(obj) != m_bgmKeyOnObjs.end())
			{
				++m_stats.bgmKeyOnSuppressed;
				return StopAction::Suppress;
			}
			m_bgmKeyOnObjs.insert(obj);
			return StopAction::AllowImmediate;
		}

		// Evaluates app::Stream::SetVolFade (0x033F0438) / app::Stream::SetVol2 (0x033F05B8):
		// - Speculative silent fades (linearVol <= 0.001f or dbVol <= -60.0f) on a known BGM stream
		//   during unconfirmed frames are deferred until ConfirmFrame so a rolled-back fade-out
		//   can never silence excluded NUSound2 stream volume while tracked streamObj+0x20 rewinds.
		// - Audible non-silent speculative fades cancel any pending silent fade and snapshot the
		//   pre-call total dB baseline so BeforeRestore immediately restores excluded volume on rollback.
		VolFadeAction EvaluateStreamSetVol(uint8_t* base, MemValidFn memValid, void* user,
		                                   uint32_t streamObjVa, float targetVolDb, uint32_t fadeFrames,
		                                   bool isSilentTarget, uint32_t curThreadVa,
		                                   bool inBgmStreamPlay = false) noexcept
		{
			if (!IsActiveFast() || !base || streamObjVa == 0u)
				return VolFadeAction::AllowImmediate;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user) ||
			    !CheckMem(memValid, user, streamObjVa, V304::kAppStreamStructSize))
			{
				return VolFadeAction::AllowImmediate;
			}
			const uint32_t handleVa = streamObjVa + V304::kAppStreamHandleOff;
			const uint32_t obj = ReadBe32(base, handleVa + 0u);
			const uint32_t hgen = ReadBe32(base, handleVa + 4u);
			const uint32_t hmagic = ReadBe32(base, handleVa + 8u);
			if (hgen != m_sessionGen || hmagic != V304::kNusHandleMagic || !InHeapLocked(obj))
				return VolFadeAction::AllowImmediate;

			const bool isBgm = inBgmStreamPlay ||
			                   (m_observedBgmStreamVa != 0u && handleVa == m_observedBgmStreamVa + V304::kAppBgmStreamHandleOff) ||
			                   IsBgmTargetLocked(base, memValid, user, obj, /*isBankHandle=*/false);
			if (!isBgm || inBgmStreamPlay)
				return VolFadeAction::AllowImmediate;

			const bool silent = isSilentTarget || !std::isfinite(targetVolDb) || targetVolDb <= -60.0f;
			if (m_curFrame <= m_lastConfirmedFrame)
			{
				if (!silent)
					CancelDeferredBgmVolFadesForObjLocked(base, obj);
				return VolFadeAction::AllowImmediate;
			}

			const float prevVol0 = ReadBeFloat(base, streamObjVa + V304::kAppStreamVol0Off);
			const float vol1 = ReadBeFloat(base, streamObjVa + V304::kAppStreamVol1Off);
			const float vol2 = ReadBeFloat(base, streamObjVa + V304::kAppStreamVol2Off);
			const float safePrev0 = std::isfinite(prevVol0) ? prevVol0 : 0.0f;
			const float safeVol1 = std::isfinite(vol1) ? vol1 : 0.0f;
			const float safeVol2 = std::isfinite(vol2) ? vol2 : 0.0f;
			const float prevTotalDb = safePrev0 + safeVol1 + safeVol2;
			const float safeTargetDb = std::isfinite(targetVolDb) ? targetVolDb : -96.0f;
			const float newTotalDb = safeTargetDb + safeVol1 + safeVol2;
			const uint32_t fadeMs = static_cast<uint32_t>(std::min<double>(
				static_cast<double>(fadeFrames) * (1000.0 / 60.0), 600000.0));

			if (silent)
			{
				auto& frameVec = m_deferredBgmVolFades[m_curFrame];
				for (PendingVolCmd& existing : frameVec)
				{
					if (existing.objPtr == obj)
					{
						existing.targetDb = newTotalDb;
						existing.fadeMs = fadeMs;
						return VolFadeAction::DeferSilentUntilConfirm;
					}
				}
				AcquirePinRefLocked(base, obj, true);
				frameVec.push_back(PendingVolCmd{ obj, newTotalDb, fadeMs, false });
				++m_stats.bgmVolFadesDeferred;
				return VolFadeAction::DeferSilentUntilConfirm;
			}

			CancelDeferredBgmVolFadesForObjLocked(base, obj);
			bool alreadyTracked = false;
			for (const auto& [fIdx, vec] : m_speculativeBgmVolBaselines)
			{
				if (fIdx > m_curFrame)
					break;
				for (const SpeculativeVolBaseline& b : vec)
				{
					if (b.objPtr == obj)
					{
						alreadyTracked = true;
						break;
					}
				}
				if (alreadyTracked)
					break;
			}
			if (!alreadyTracked)
			{
				AcquirePinRefLocked(base, obj, true);
				m_speculativeBgmVolBaselines[m_curFrame].push_back(SpeculativeVolBaseline{ obj, prevTotalDb });
			}
			return VolFadeAction::AllowImmediate;
		}

		// Guards app::BgmPlayer::Update (0x0311A048 -> 0x0311A264..0x0311A38C) against rollback
		// loop-wraparound inflation: if rollback rewinds tracked BgmPlayer+0x2E0 (lastPos) back
		// across a loop wrap that ALREADY occurred in excluded NUSound2, sync +0x2E0/+0x2E8 to
		// the stream's true monotonic wrap state BEFORE CallOriginal so loopCount (+0x2E8) never
		// falsely increments and triggers premature loop-limit FadeOutBgm (0x02A616DC).
		void OnBgmPlayerUpdateBegin(uint8_t* base, MemValidFn memValid, void* user,
		                            uint32_t bgmPlayerVa, uint32_t curThreadVa) noexcept
		{
			if (!IsActiveFast() || !base || bgmPlayerVa == 0u)
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user) ||
			    !CheckMem(memValid, user, bgmPlayerVa, V304::kAppBgmPlayerStructMinSize))
			{
				return;
			}
			const uint32_t activeFlag = ReadBe32(base, bgmPlayerVa + V304::kAppBgmPlayerActiveFlagOff);
			if (activeFlag == 0u)
			{
				m_loopGuard = BgmLoopGuard{};
				return;
			}
			const uint32_t bgmStreamVa = bgmPlayerVa + V304::kAppBgmPlayerStreamOff;
			const uint32_t handleVa = bgmStreamVa + V304::kAppBgmStreamHandleOff;
			const uint32_t obj = ReadBe32(base, handleVa + 0u);
			const uint32_t hgen = ReadBe32(base, handleVa + 4u);
			const uint32_t hmagic = ReadBe32(base, handleVa + 8u);
			if (hgen != m_sessionGen || hmagic != V304::kNusHandleMagic || !InHeapLocked(obj))
				return;
			m_observedBgmStreamVa = bgmStreamVa;
			RecordBgmObjLocked(base, obj, m_heapBase, m_heapEnd);

			const uint32_t lastPos = ReadBe32(base, bgmPlayerVa + V304::kAppBgmPlayerLastPosOff);
			const uint32_t loopCount = ReadBe32(base, bgmPlayerVa + V304::kAppBgmPlayerLoopCountOff);
			if (!m_loopGuard.initialized || m_loopGuard.objPtr != obj)
			{
				m_loopGuard = BgmLoopGuard{ true, obj, lastPos, loopCount };
				return;
			}
			if (lastPos > m_loopGuard.realLastPos || loopCount != m_loopGuard.realLoopCount)
			{
				if (m_writePrep)
					m_writePrep(bgmPlayerVa + V304::kAppBgmPlayerLastPosOff, 12u, m_writePrepUser);
				WriteBe32(base, bgmPlayerVa + V304::kAppBgmPlayerLastPosOff, m_loopGuard.realLastPos);
				WriteBe32(base, bgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, m_loopGuard.realLoopCount);
				++m_stats.bgmLoopWrapGuarded;
			}
		}

		void OnBgmPlayerUpdateAfterOrig(uint8_t* base, MemValidFn memValid, void* user,
		                                uint32_t bgmPlayerVa, uint32_t curThreadVa) noexcept
		{
			if (!IsActiveFast() || !base || bgmPlayerVa == 0u)
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || !m_loopGuard.initialized || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user) ||
			    !CheckMem(memValid, user, bgmPlayerVa, V304::kAppBgmPlayerStructMinSize))
			{
				return;
			}
			const uint32_t activeFlag = ReadBe32(base, bgmPlayerVa + V304::kAppBgmPlayerActiveFlagOff);
			if (activeFlag == 0u)
			{
				m_loopGuard = BgmLoopGuard{};
				return;
			}
			const uint32_t handleVa = bgmPlayerVa + V304::kAppBgmPlayerStreamOff + V304::kAppBgmStreamHandleOff;
			const uint32_t obj = ReadBe32(base, handleVa + 0u);
			const uint32_t hgen = ReadBe32(base, handleVa + 4u);
			const uint32_t hmagic = ReadBe32(base, handleVa + 8u);
			if (hgen != m_sessionGen || hmagic != V304::kNusHandleMagic || obj != m_loopGuard.objPtr)
				return;

			const uint32_t postPos = ReadBe32(base, bgmPlayerVa + V304::kAppBgmPlayerLastPosOff);
			const uint32_t postLoopCount = ReadBe32(base, bgmPlayerVa + V304::kAppBgmPlayerLoopCountOff);
			m_loopGuard.realLastPos = postPos;
			if (postLoopCount > m_loopGuard.realLoopCount)
			{
				m_loopGuard.realLoopCount += 1u;
				if (postLoopCount != m_loopGuard.realLoopCount)
				{
					if (m_writePrep)
						m_writePrep(bgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, 4u, m_writePrepUser);
					WriteBe32(base, bgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, m_loopGuard.realLoopCount);
					++m_stats.bgmLoopWrapGuarded;
				}
			}
			else if (postLoopCount < m_loopGuard.realLoopCount)
			{
				if (m_writePrep)
					m_writePrep(bgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, 4u, m_writePrepUser);
				WriteBe32(base, bgmPlayerVa + V304::kAppBgmPlayerLoopCountOff, m_loopGuard.realLoopCount);
			}
		}
		// rollback trigger shifts within kBgmStreamRollbackWindowFrames): if a recent unconfirmed
		// frame already created a live BGM stream via unhooked nusc::Stream::Play*, re-attach the
		// live pinned SoundObj and restore BgmStream struct fields without restarting the stream.
		bool OnBgmStreamPlayBegin(uint8_t* base, MemValidFn memValid, void* user,
		                          uint32_t bgmStreamVa, uint32_t arg4, uint32_t arg5, uint32_t arg6,
		                          uint32_t curThreadVa,
		                          uint32_t& outMatchedObj,
		                          std::array<uint8_t, V304::kAppBgmStreamStructSize>& outStructBytes) noexcept
		{
			outMatchedObj = 0u;
			if (!IsActiveFast() || !base || bgmStreamVa == 0u)
				return false;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user))
				return false;
			const uint32_t h4 = HashBgmStreamArg4(base, memValid, user, arg4);

			auto bestMapIt = m_bgmStreamHistory.end();
			size_t bestIdx = 0u;
			int32_t bestDist = kBgmStreamRollbackWindowFrames + 1;
			const int32_t loFrame = m_curFrame - kBgmStreamRollbackWindowFrames;
			const int32_t hiFrame = m_curFrame + kBgmStreamRollbackWindowFrames;
			for (auto it = m_bgmStreamHistory.lower_bound(loFrame);
			     it != m_bgmStreamHistory.end() && it->first <= hiFrame; ++it)
			{
				const int32_t dist = (it->first >= m_curFrame) ? (it->first - m_curFrame) : (m_curFrame - it->first);
				if (dist >= bestDist)
					continue;
				auto& vec = it->second;
				for (size_t i = 0u; i < vec.size(); ++i)
				{
					const BgmStreamEntry& cand = vec[i];
					if (!cand.matched && cand.bgmStreamVa == bgmStreamVa && cand.arg4Hash == h4 &&
					    cand.arg5 == arg5 && cand.arg6 == arg6 && InHeapLocked(cand.objPtr) &&
					    ReadBe32(base, cand.objPtr + V304::kNusObjRefCountOff) > 0u &&
					    !HasExecutedStopLocked(cand.objPtr))
					{
						bestMapIt = it;
						bestIdx = i;
						bestDist = dist;
						break;
					}
				}
			}
			if (bestMapIt == m_bgmStreamHistory.end())
			{
				// Check if a rescued live stream on bgmStreamVa matches the exact same track request
				// (e.g. rollback shifted BgmStream::Play past ConfirmFrame of the original frame).
				if (auto rit = m_rescuedBgmStreams.find(bgmStreamVa); rit != m_rescuedBgmStreams.end())
				{
					const RescuedBgmStream& r = rit->second;
					const bool heapAlive = InHeapLocked(r.objPtr) &&
					                       ReadBe32(base, r.objPtr + V304::kNusObjRefCountOff) > 0u;
					const bool alreadyStopped = HasExecutedStopLocked(r.objPtr);
					if (!heapAlive || alreadyStopped)
					{
						// Rescued stream was already stopped/freed in NUSound2: never re-attach guest
						// to silence; drop the dead rescued entry and release its rescue pin cleanly.
						const uint32_t deadObj = r.objPtr;
						m_rescuedBgmStreams.erase(rit);
						CancelDeferredBgmStopsForObjLocked(base, deadObj, /*onlyPause=*/false);
						ReleasePinRefLocked(base, deadObj, true);
						return false;
					}
					if (r.arg4Hash == h4 && r.arg5 == arg5 && r.arg6 == arg6)
					{
						CancelDeferredBgmStopsForObjLocked(base, r.objPtr, /*onlyPause=*/false);
						outMatchedObj = r.objPtr;
						outStructBytes = r.structBytes;
						// Transfer the rescued stream's 1 pin directly into m_history[m_curFrame].
						m_history[m_curFrame].push_back(SoundEntry{ 0u, h4, r.objPtr, true, true });
						BgmStreamEntry reattached{};
						reattached.bgmStreamVa = bgmStreamVa;
						reattached.arg4Hash = h4;
						reattached.arg5 = arg5;
						reattached.arg6 = arg6;
						reattached.objPtr = r.objPtr;
						reattached.supersededObj = r.supersededObj;
						reattached.supersededStoppedImmediate = true;
						reattached.matched = true;
						reattached.structBytes = r.structBytes;
						m_bgmStreamHistory[m_curFrame].push_back(reattached);
						m_rescuedBgmStreams.erase(rit);
						RecordBgmObjLocked(base, outMatchedObj, m_heapBase, m_heapEnd);
						++m_stats.bgmPreserved;
						return true;
					}
				}
				return false;
			}

			const int32_t matchedFrame = bestMapIt->first;
			BgmStreamEntry e = bestMapIt->second[bestIdx];
			CancelDeferredBgmStopsForObjLocked(base, e.objPtr, /*onlyPause=*/false);
			e.matched = true;
			if (matchedFrame != m_curFrame)
			{
				bestMapIt->second.erase(bestMapIt->second.begin() + static_cast<ptrdiff_t>(bestIdx));
				if (bestMapIt->second.empty())
					m_bgmStreamHistory.erase(bestMapIt);
				m_bgmStreamHistory[m_curFrame].push_back(e);
			}
			else
			{
				bestMapIt->second[bestIdx].matched = true;
			}

			outMatchedObj = e.objPtr;
			outStructBytes = e.structBytes;
			// If bgmStreamVa currently points to a different prior BGM stream that has not already
			// been stopped immediately, queue deferred Stop for the superseded stream so both tracks
			// never overlap after ConfirmFrame.
			const uint32_t handleVa = bgmStreamVa + V304::kAppBgmStreamHandleOff;
			if (CheckMem(memValid, user, handleVa, 12u))
			{
				const uint32_t prevObj = ReadBe32(base, handleVa + 0u);
				const uint32_t prevGen = ReadBe32(base, handleVa + 4u);
				const uint32_t prevMagic = ReadBe32(base, handleVa + 8u);
				const auto smIt = m_stoppedMask.find(prevObj);
				const bool alreadyStopped =
					(smIt != m_stoppedMask.end() && (smIt->second & 1u) != 0u) ||
					(e.supersededStoppedImmediate && e.supersededObj == prevObj) ||
					(m_bgmImmediateStoppedObjs.find(prevObj) != m_bgmImmediateStoppedObjs.end());
				if (prevObj != 0u && prevObj != e.objPtr && prevGen == m_sessionGen &&
				    prevMagic == V304::kNusHandleMagic && InHeapLocked(prevObj) &&
				    !alreadyStopped && m_curFrame > m_lastConfirmedFrame)
				{
					AcquirePinRefLocked(base, prevObj, true);
					m_deferredBgmStops[m_curFrame].push_back(
						PendingStopCmd{ prevObj, 0u, false, false, true, false, handleVa });
					++m_stats.bgmStopsDeferred;
				}
			}
			if (const auto sit = m_history.find(matchedFrame); sit != m_history.end())
			{
				auto& svec = sit->second;
				for (size_t i = 0u; i < svec.size(); ++i)
				{
					if (svec[i].objPtr == e.objPtr && (svec[i].isBgm || !svec[i].matched))
					{
						SoundEntry moved = svec[i];
						moved.matched = true;
						moved.isBgm = true;
						if (matchedFrame != m_curFrame)
						{
							svec.erase(svec.begin() + static_cast<ptrdiff_t>(i));
							if (svec.empty())
								m_history.erase(sit);
							m_history[m_curFrame].push_back(moved);
						}
						else
						{
							svec[i] = moved;
						}
						break;
					}
				}
			}
			RecordBgmObjLocked(base, e.objPtr, m_heapBase, m_heapEnd);
			++m_stats.bgmPreserved;
			return true;
		}

		// Called right before CallOriginal inside HookBgmStreamPlay when OnBgmStreamPlayBegin
		// did not deduplicate: collects any rescued or unmatched rolled-back stream still
		// occupying NUSound2's single BGM stream slot on bgmStreamVa so the caller stops it
		// (and releases its transferred pin via ReleaseStoppedPins) before opening the new track.
		void PrepareBgmStreamPlayReplace(uint8_t* base, MemValidFn memValid, void* user,
		                                 uint32_t bgmStreamVa, uint32_t curThreadVa,
		                                 std::vector<uint32_t>& outOrphanStops,
		                                 uint32_t& outSessionGen) noexcept
		{
			outOrphanStops.clear();
			outSessionGen = 0u;
			if (!IsActiveFast() || !base || bgmStreamVa == 0u)
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user))
				return;
			m_lastInBgmPlayStoppedObj = 0u;
			outSessionGen = m_sessionGen;

			uint32_t curGuestObj = 0u;
			const uint32_t handleVa = bgmStreamVa + V304::kAppBgmStreamHandleOff;
			if (CheckMem(memValid, user, handleVa, 12u))
			{
				const uint32_t o = ReadBe32(base, handleVa + 0u);
				const uint32_t g = ReadBe32(base, handleVa + 4u);
				const uint32_t m = ReadBe32(base, handleVa + 8u);
				if (g == m_sessionGen && m == V304::kNusHandleMagic && InHeapLocked(o))
					curGuestObj = o;
			}

			if (auto rit = m_rescuedBgmStreams.find(bgmStreamVa); rit != m_rescuedBgmStreams.end())
			{
				const uint32_t rescuedObj = rit->second.objPtr;
				m_rescuedBgmStreams.erase(rit);
				if (rescuedObj != 0u && rescuedObj != curGuestObj && InHeapLocked(rescuedObj))
				{
					CancelDeferredBgmStopsForObjLocked(base, rescuedObj, /*onlyPause=*/false);
					outOrphanStops.push_back(rescuedObj);
				}
				else if (rescuedObj != 0u)
				{
					ReleasePinRefLocked(base, rescuedObj, true);
				}
			}

			// Also stop any unconfirmed unmatched speculative stream on bgmStreamVa that is still
			// occupying NUSound2's single stream channel while guest handle points elsewhere.
			for (auto bit = m_bgmStreamHistory.begin(); bit != m_bgmStreamHistory.end();)
			{
				auto& vec = bit->second;
				const int32_t f = bit->first;
				size_t keep = 0u;
				for (size_t i = 0u; i < vec.size(); ++i)
				{
					if (!vec[i].matched && vec[i].bgmStreamVa == bgmStreamVa &&
					    vec[i].objPtr != 0u && vec[i].objPtr != curGuestObj &&
					    InHeapLocked(vec[i].objPtr))
					{
						const uint32_t orphanObj = vec[i].objPtr;
						bool transferredFromHistory = false;
						if (auto hit = m_history.find(f); hit != m_history.end())
						{
							auto& hvec = hit->second;
							for (size_t j = 0u; j < hvec.size(); ++j)
							{
								if (hvec[j].objPtr == orphanObj)
								{
									hvec.erase(hvec.begin() + static_cast<ptrdiff_t>(j));
									transferredFromHistory = true;
									break;
								}
							}
							if (hvec.empty())
								m_history.erase(hit);
						}
						CancelDeferredBgmStopsForObjLocked(base, orphanObj, /*onlyPause=*/false);
						if (!transferredFromHistory)
							AcquirePinRefLocked(base, orphanObj, true);
						outOrphanStops.push_back(orphanObj);
					}
					else
					{
						vec[keep++] = vec[i];
					}
				}
				vec.resize(keep);
				if (vec.empty())
					bit = m_bgmStreamHistory.erase(bit);
				else
					++bit;
			}
		}

		// Observes AND pins newly started app::BgmStream::Play SoundObjs so BeforeRestore can
		// never drop refCount -> 0 when rolling back a mid-match stream start (e.g. stage intro
		// BGM, pinch/Hurry-Up, or Sudden Death track switch).
		void OnBgmStreamPlayAfterOrig(uint8_t* base, MemValidFn memValid, void* user,
		                              uint32_t bgmStreamVa, uint32_t arg4, uint32_t arg5, uint32_t arg6,
		                              uint32_t curThreadVa, uint32_t supersededObj = 0u) noexcept
		{
			if (!base || bgmStreamVa == 0u ||
			    static_cast<uint64_t>(bgmStreamVa) + V304::kAppBgmStreamStructSize > UINT32_MAX)
				return;
			std::lock_guard lk(m_mtx);
			uint32_t sgen = 0u;
			uint32_t heapBase = 0u;
			uint32_t heapEnd = 0u;
			if (!ReadNusHeapWindowLocked(base, memValid, user, sgen, heapBase, heapEnd))
				return;
			SyncObservedSessionGenLocked(sgen);
			m_observedBgmStreamVa = bgmStreamVa;
			const uint32_t handleVa = bgmStreamVa + V304::kAppBgmStreamHandleOff;
			if (!CheckMem(memValid, user, handleVa, 12u))
				return;
			const uint32_t obj = ReadBe32(base, handleVa + 0u);
			const uint32_t hgen = ReadBe32(base, handleVa + 4u);
			const uint32_t hmagic = ReadBe32(base, handleVa + 8u);
			if (hgen != sgen || hmagic != V304::kNusHandleMagic || !AddrInHeapRange(obj, heapBase, heapEnd))
				return;
			RecordBgmObjLocked(base, obj, heapBase, heapEnd);

			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) || sgen != m_sessionGen)
				return;
			m_bgmImmediateStoppedObjs.erase(obj);
			m_bgmKeyOnObjs.erase(obj);
			uint32_t effSuperseded = (supersededObj != 0u && supersededObj != obj) ? supersededObj : 0u;
			if (effSuperseded == 0u && m_lastInBgmPlayStoppedObj != 0u && m_lastInBgmPlayStoppedObj != obj)
				effSuperseded = m_lastInBgmPlayStoppedObj;
			m_lastInBgmPlayStoppedObj = 0u;
			const bool supersededStopped =
				(effSuperseded != 0u) &&
				(m_bgmImmediateStoppedObjs.find(effSuperseded) != m_bgmImmediateStoppedObjs.end());
			const uint32_t h4 = HashBgmStreamArg4(base, memValid, user, arg4);
			AcquirePinRefLocked(base, obj, true);
			m_history[m_curFrame].push_back(SoundEntry{ 0u, h4, obj, true, true });
			BgmStreamEntry entry{};
			entry.bgmStreamVa = bgmStreamVa;
			entry.arg4Hash = h4;
			entry.arg5 = arg5;
			entry.arg6 = arg6;
			entry.objPtr = obj;
			entry.supersededObj = effSuperseded;
			entry.supersededStoppedImmediate = supersededStopped;
			entry.matched = true;
			if (CheckMem(memValid, user, bgmStreamVa, V304::kAppBgmStreamStructSize))
				std::memcpy(entry.structBytes.data(), base + bgmStreamVa, V304::kAppBgmStreamStructSize);
			m_bgmStreamHistory[m_curFrame].push_back(entry);
			++m_stats.playsRecorded;
		}

		// Erases unloaded menu/stage BGM banks from m_sessionBgmBanks even while rollback is
		// inactive so later heap address reuse for SFX banks cannot misclassify SFX as BGM.
		void OnInactiveBankUnload(const uint8_t* base, MemValidFn memValid, void* user, uint32_t bankImpl) noexcept
		{
			if (!base || bankImpl == 0u)
				return;
			std::lock_guard lk(m_mtx);
			const uint64_t bankHdr64 = static_cast<uint64_t>(bankImpl) + V304::kAppNusBankImplHandleOff;
			if (bankHdr64 > UINT32_MAX || !CheckMem(memValid, user, static_cast<uint32_t>(bankHdr64), 12u))
				return;
			const uint32_t bankObj = ReadBe32(base, static_cast<uint32_t>(bankHdr64));
			if (bankObj != 0u)
			{
				m_sessionBgmBanks.erase(bankObj);
				m_bgmBanks.erase(bankObj);
			}
		}

		bool ShouldSuppressStopOrKeyOff(uint8_t* base, MemValidFn memValid, void* user,
		                                uint32_t handle, bool isKeyOff, uint32_t curThreadVa) noexcept
		{
			return EvaluateStopOrKeyOff(base, memValid, user, handle, 0u, isKeyOff, false, curThreadVa) !=
			       StopAction::AllowImmediate;
		}

		void OnHandleBindAfterOrig(uint8_t* base, MemValidFn memValid, void* user,
		                           uint32_t handle, uint32_t obj, uint32_t rc,
		                           uint32_t curThreadVa) noexcept
		{
			if (!IsActiveFast() || rc != 0u || !base)
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    !NusGenValidLocked(base, memValid, user))
				return;
			if (InExcludedRamLocked(handle) || !InHeapLocked(obj))
				return;
			AddDeltaLocked(base, obj, +1, true);
			++m_stats.bindOps;
		}

		void OnHandleReleaseBeforeOrig(uint8_t* base, MemValidFn memValid, void* user,
		                               uint32_t handle, uint32_t curThreadVa) noexcept
		{
			if (!IsActiveFast() || !base)
				return;
			std::lock_guard lk(m_mtx);
			if (!m_active || !m_inFrame || IsExcludedThreadLocked(curThreadVa) ||
			    InExcludedRamLocked(handle) || !NusGenValidLocked(base, memValid, user) ||
			    !CheckMem(memValid, user, handle, 12u))
				return;
			const uint32_t obj = ReadBe32(base, handle + 0u);
			const uint32_t hgen = ReadBe32(base, handle + 4u);
			const uint32_t hmagic = ReadBe32(base, handle + 8u);
			if (obj != 0u && hgen == m_sessionGen && hmagic == V304::kNusHandleMagic && InHeapLocked(obj))
			{
				// Pin BEFORE Release_orig decrements refcount so 1 -> 2 -> 1 (never hits 0).
				AddDeltaLocked(base, obj, -1, true);
				++m_stats.releaseOps;
			}
		}

		void OnBankUnloadBegin(uint8_t* base, MemValidFn memValid, void* user,
		                       uint32_t bankImpl,
		                       std::vector<uint32_t>& outToStop,
		                       uint32_t& outSessionGen,
		                       bool* outDeferUnload = nullptr,
		                       bool confirmedDispatch = false,
		                       bool callerFreesBankAfterReturn = false) noexcept
		{
			outToStop.clear();
			outSessionGen = 0u;
			if (outDeferUnload)
				*outDeferUnload = false;
			if (!IsActiveFast() || !base || bankImpl == 0u)
				return;
			std::lock_guard lk(m_mtx);
			const uint64_t bankHdr64 = static_cast<uint64_t>(bankImpl) + V304::kAppNusBankImplHandleOff;
			if (!m_active || !NusGenValidLocked(base, memValid, user) ||
			    bankHdr64 > UINT32_MAX || !CheckMem(memValid, user, static_cast<uint32_t>(bankHdr64), 12u))
				return;
			const uint32_t bankHdr = static_cast<uint32_t>(bankHdr64);
			const uint32_t bankObj = ReadBe32(base, bankHdr + 0u);
			const uint32_t bgen = ReadBe32(base, bankHdr + 4u);
			if (bgen != m_sessionGen || !InHeapLocked(bankObj))
				return;
			outSessionGen = m_sessionGen;

			// Defer speculative BGM bank unloads until frame confirmation so a rollback never
			// leaves a live BGM bank unloaded in excluded NUSound2 RAM. Never defer after
			// MatchResult is confirmed or when caller 0x033ED534 immediately frees bankImpl.
			const bool isBgmBank = IsBgmTargetLocked(base, memValid, user, bankObj, true);
			if (isBgmBank && !confirmedDispatch && !m_matchEndConfirmed && !callerFreesBankAfterReturn &&
			    m_inFrame && m_curFrame > m_lastConfirmedFrame)
			{
				bool alreadyQueued = false;
				for (const auto& [fIdx, vec] : m_deferredBgmBankUnloads)
				{
					if (fIdx > m_curFrame)
						break;
					for (uint32_t queuedImpl : vec)
					{
						if (queuedImpl == bankImpl)
						{
							alreadyQueued = true;
							break;
						}
					}
					if (alreadyQueued)
						break;
				}
				if (!alreadyQueued)
				{
					m_deferredBgmBankUnloads[m_curFrame].push_back(bankImpl);
					++m_stats.bgmBankUnloadsDeferred;
				}
				if (outDeferUnload)
					*outDeferUnload = true;
				return;
			}

			// Executing app::NusBankImpl::Unload (0x033EBC0C): stop & flush active voices held in
			// m_history / m_rescuedBgmStreams / m_deferredBgmStops / m_pendingStops for the unloading
			// bank so BankObj+0x38 (activeSoundCount) reaches 0 and BankObj::Update (0x0367D5B0) sets
			// BankObj+0x41 = 1 instead of spinning in Loop 3 (0x033EBCBC, #173).
			// NEVER erase m_deltas pins for BankObj OR its child SoundObjs here:
			//  - Retail SoundObj::Update (0x03682A00..0x03682A70) decrements BankObj+0x38 via
			//    bankObj->vtable[+0xBC] (0x0367D870) and sets SoundObj+0x5D = 1 the moment voices
			//    stop, with ZERO checks on SoundObj+0x18 (external handle refcount / rollback pin).
			//  - Retail SoundObj::~SoundObj (0x0368195C -> 0x0368DDD0 -> 0x03674148) never
			//    dereferences SoundObj+0x30 (BankRef) or BankObj, so keeping stopped child SoundObjs
			//    pinned in m_deltas until ConfirmFrame/EndMatch is safe after BankObj unloads.
			//  - Flushing child SoundObj m_deltas pins on an unconfirmed frame (e.g. Sudden Death
			//    stage bank teardown + reload while rollback is active) dropped SoundObj+0x18 to 0,
			//    letting NusDeviceThread GC free SoundObj into NusHeap where the reloaded stage
			//    .nus3bank DTON tone table overwrote SoundObj+0x2C -> rollback resurrected the tracked
			//    MEM2 SoundHandle -> Handle::IsInvalid (0x03673234, LR=0x036732A8) branched to ASCII
			//    "!snd_se_stag..." -> permanent hard freeze (#402).
			std::vector<uint32_t> flushedObjs;
			auto matchesUnloadingBank = [&](uint32_t obj) noexcept -> bool {
				return IsObjOwnedByBankLocked(base, memValid, user, obj, bankObj, isBgmBank);
			};

			for (auto hit = m_history.begin(); hit != m_history.end();)
			{
				auto& vec = hit->second;
				size_t keep = 0u;
				for (size_t i = 0; i < vec.size(); ++i)
				{
					if (vec[i].bankObj == bankObj || matchesUnloadingBank(vec[i].objPtr))
					{
						outToStop.push_back(vec[i].objPtr);
						flushedObjs.push_back(vec[i].objPtr);
					}
					else
					{
						vec[keep++] = vec[i];
					}
				}
				vec.resize(keep);
				if (vec.empty())
					hit = m_history.erase(hit);
				else
					++hit;
			}

			for (auto rit = m_rescuedBgmStreams.begin(); rit != m_rescuedBgmStreams.end();)
			{
				if (matchesUnloadingBank(rit->second.objPtr))
				{
					outToStop.push_back(rit->second.objPtr);
					flushedObjs.push_back(rit->second.objPtr);
					rit = m_rescuedBgmStreams.erase(rit);
				}
				else
				{
					++rit;
				}
			}

			// Scrub matching BGM bank entries from m_bgmStreamHistory so a subsequent ConfirmFrame
			// or OnBgmStreamPlayBegin can never rescue/re-pin an already-unloaded stream object
			// (pin ownership belongs to m_history and was already transferred into outToStop above).
			for (auto bit = m_bgmStreamHistory.begin(); bit != m_bgmStreamHistory.end();)
			{
				auto& vec = bit->second;
				size_t keep = 0u;
				for (size_t i = 0u; i < vec.size(); ++i)
				{
					if (matchesUnloadingBank(vec[i].objPtr))
						flushedObjs.push_back(vec[i].objPtr);
					else
						vec[keep++] = vec[i];
				}
				vec.resize(keep);
				if (vec.empty())
					bit = m_bgmStreamHistory.erase(bit);
				else
					++bit;
			}

			for (auto dit = m_deferredBgmStops.begin(); dit != m_deferredBgmStops.end();)
			{
				auto& vec = dit->second;
				size_t keep = 0u;
				for (size_t i = 0; i < vec.size(); ++i)
				{
					if (matchesUnloadingBank(vec[i].objPtr))
					{
						flushedObjs.push_back(vec[i].objPtr);
						ReleasePinRefLocked(base, vec[i].objPtr, true);
					}
					else
					{
						vec[keep++] = vec[i];
					}
				}
				vec.resize(keep);
				if (vec.empty())
					dit = m_deferredBgmStops.erase(dit);
				else
					++dit;
			}

			if (!m_pendingStops.empty())
			{
				size_t keep = 0u;
				for (size_t i = 0; i < m_pendingStops.size(); ++i)
				{
					if (matchesUnloadingBank(m_pendingStops[i].objPtr))
					{
						flushedObjs.push_back(m_pendingStops[i].objPtr);
						ReleasePinRefLocked(base, m_pendingStops[i].objPtr, true);
					}
					else
					{
						m_pendingStops[keep++] = m_pendingStops[i];
					}
				}
				m_pendingStops.resize(keep);
			}

			m_bgmBanks.erase(bankObj);
			m_sessionBgmBanks.erase(bankObj);
			m_bgmKeyOnObjs.erase(bankObj);
			for (auto mit = m_objToBank.begin(); mit != m_objToBank.end();)
			{
				if (mit->second == bankObj)
					mit = m_objToBank.erase(mit);
				else
					++mit;
			}
			for (uint32_t obj : flushedObjs)
			{
				m_objToBank.erase(obj);
				m_bgmObjs.erase(obj);
				m_sessionBgmObjs.erase(obj);
				m_bgmKeyOnObjs.erase(obj);
			}
			if (!outToStop.empty() || !flushedObjs.empty())
				++m_stats.bankUnloadsFlushed;
		}

		Stats GetStats() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_stats;
		}

		size_t PendingStopCount() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_pendingStops.size() + m_pendingVolCmds.size() + m_pendingBankUnloads.size();
		}

	private:
		static bool AddrInHeapRange(uint32_t addr, uint32_t heapBase, uint32_t heapEnd,
		                            uint32_t size = V304::kNusObjRefCountOff + 4u) noexcept
		{
			if (heapEnd <= heapBase || addr < heapBase || addr >= heapEnd)
				return false;
			if (static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) > static_cast<uint64_t>(heapEnd))
				return false;
			return (addr & 3u) == 0u;
		}

		bool ReadNusHeapWindowLocked(const uint8_t* base, MemValidFn memValid, void* user,
		                             uint32_t& outSessionGen, uint32_t& outHeapBase, uint32_t& outHeapEnd) const noexcept
		{
			if (m_active && m_heapEnd > m_heapBase)
			{
				if (!NusGenValidLocked(base, memValid, user))
					return false;
				outSessionGen = m_sessionGen;
				outHeapBase = m_heapBase;
				outHeapEnd = m_heapEnd;
				return true;
			}
			if (!CheckMem(memValid, user, V304::kNusSessionGenVa, 4u) ||
			    !CheckMem(memValid, user, V304::kNusHeapBaseVa, 8u) ||
			    !CheckMem(memValid, user, V304::kNusInitializedVa, 1u))
				return false;
			if (base[V304::kNusInitializedVa] == 0u)
				return false;
			const uint32_t hBase = ReadBe32(base, V304::kNusHeapBaseVa);
			const uint32_t hSize = ReadBe32(base, V304::kNusHeapSizeVa);
			if (hBase == 0u || hSize < 4096u || !CheckMem(memValid, user, hBase, hSize))
				return false;
			outSessionGen = ReadBe32(base, V304::kNusSessionGenVa);
			outHeapBase = hBase;
			outHeapEnd = hBase + hSize;
			return true;
		}

		void SyncObservedSessionGenLocked(uint32_t sgen) noexcept
		{
			if (m_sessionGenObserved != sgen)
			{
				m_sessionGenObserved = sgen;
				m_sessionBgmBanks.clear();
				m_sessionBgmObjs.clear();
			}
		}

		static uint32_t HashBgmStreamArg4(const uint8_t* base, MemValidFn memValid, void* user, uint32_t arg4) noexcept
		{
			uint32_t h = 2166136261u;
			if (base && arg4 != 0u && CheckMem(memValid, user, arg4, 1u))
			{
				bool looksLikeAscii = true;
				uint32_t len = 0u;
				for (; len < 64u; ++len)
				{
					const uint64_t a64 = static_cast<uint64_t>(arg4) + len;
					if (a64 > UINT32_MAX || !CheckMem(memValid, user, static_cast<uint32_t>(a64), 1u))
						break;
					const uint8_t c = base[static_cast<uint32_t>(a64)];
					if (c == 0u)
						break;
					if (c < 0x20u || c > 0x7Eu)
					{
						looksLikeAscii = false;
						break;
					}
					h = (h ^ c) * 16777619u;
				}
				if (looksLikeAscii && len > 0u)
					return h;
			}
			return arg4;
		}

		void PruneDeadSessionBgmLocked(const uint8_t* base, uint32_t heapBase, uint32_t heapEnd) noexcept
		{
			for (auto it = m_sessionBgmBanks.begin(); it != m_sessionBgmBanks.end();)
			{
				bool dead = !AddrInHeapRange(*it, heapBase, heapEnd, V304::kNusBankObjUnloadedFlagOff + 1u);
				if (!dead && base)
				{
					const uint32_t refCnt = ReadBe32(base, *it + V304::kNusObjRefCountOff);
					const uint8_t unloaded = base[*it + V304::kNusBankObjUnloadedFlagOff];
					const uint32_t vtbl = ReadBe32(base, *it + V304::kNusObjVtableOff);
					if (refCnt == 0u || unloaded != 0u || (vtbl != 0u && !V304::IsValidBankObjVtableVa(vtbl)))
						dead = true;
				}
				if (dead)
					it = m_sessionBgmBanks.erase(it);
				else
					++it;
			}
			for (auto it = m_sessionBgmObjs.begin(); it != m_sessionBgmObjs.end();)
			{
				if (!AddrInHeapRange(*it, heapBase, heapEnd) ||
				    (base && ReadBe32(base, *it + V304::kNusObjRefCountOff) == 0u))
					it = m_sessionBgmObjs.erase(it);
				else
					++it;
			}
		}

		void RecordBgmObjLocked(const uint8_t* base, uint32_t obj, uint32_t heapBase, uint32_t heapEnd) noexcept
		{
			if (m_sessionBgmObjs.size() >= 256u)
				PruneDeadSessionBgmLocked(base, heapBase, heapEnd);
			m_sessionBgmObjs.insert(obj);
			if (m_active)
				m_bgmObjs.insert(obj);
		}

		void ScanBgmManagerLocked(const uint8_t* base, MemValidFn memValid, void* user,
		                          uint32_t bgmMgrVa, uint32_t sgen,
		                          uint32_t heapBase, uint32_t heapEnd) noexcept
		{
			if (!base || bgmMgrVa == 0u)
				return;
			for (uint32_t i = 0u; i < V304::kAppBgmBankSlotCount; ++i)
			{
				const uint64_t slot64 = static_cast<uint64_t>(bgmMgrVa) + V304::kAppBgmBankArrayOff +
				                        static_cast<uint64_t>(i) * V304::kAppBgmBankSlotStride;
				if (slot64 > UINT32_MAX || !CheckMem(memValid, user, static_cast<uint32_t>(slot64), 12u))
					continue;
				const uint32_t slotVa = static_cast<uint32_t>(slot64);
				if (ReadBe32(base, slotVa + 8u) == 0xFFFFFFFFu)
					continue;
				const uint32_t bankImpl = ReadBe32(base, slotVa + 4u);
				const uint64_t bankHdr64 = static_cast<uint64_t>(bankImpl) + V304::kAppNusBankImplHandleOff;
				if (bankImpl == 0u || bankHdr64 > UINT32_MAX ||
				    !CheckMem(memValid, user, static_cast<uint32_t>(bankHdr64), 12u))
					continue;
				const uint32_t bankHdr = static_cast<uint32_t>(bankHdr64);
				const uint32_t bankObj = ReadBe32(base, bankHdr + 0u);
				const uint32_t bgen = ReadBe32(base, bankHdr + 4u);
				if (bgen == sgen && AddrInHeapRange(bankObj, heapBase, heapEnd))
				{
					m_sessionBgmBanks.insert(bankObj);
					if (m_active && sgen == m_sessionGen)
						m_bgmBanks.insert(bankObj);
				}
			}

			const uint64_t curH64 = static_cast<uint64_t>(bgmMgrVa) + V304::kAppBgmCurrentHandleOff;
			if (curH64 <= UINT32_MAX && CheckMem(memValid, user, static_cast<uint32_t>(curH64), 12u))
			{
				const uint32_t curH = static_cast<uint32_t>(curH64);
				const uint32_t obj = ReadBe32(base, curH + 0u);
				const uint32_t hgen = ReadBe32(base, curH + 4u);
				const uint32_t hmagic = ReadBe32(base, curH + 8u);
				if (hgen == sgen && hmagic == V304::kNusHandleMagic &&
				    AddrInHeapRange(obj, heapBase, heapEnd))
				{
					RecordBgmObjLocked(base, obj, heapBase, heapEnd);
				}
			}
		}

		bool ScanBgmStreamHandleLocked(const uint8_t* base, MemValidFn memValid, void* user,
		                               uint32_t bgmStreamVa, uint32_t sgen,
		                               uint32_t heapBase, uint32_t heapEnd) noexcept
		{
			if (!base || bgmStreamVa == 0u)
				return false;
			const uint64_t handle64 = static_cast<uint64_t>(bgmStreamVa) + V304::kAppBgmStreamHandleOff;
			if (handle64 > UINT32_MAX || !CheckMem(memValid, user, static_cast<uint32_t>(handle64), 12u))
				return false;
			const uint32_t hVa = static_cast<uint32_t>(handle64);
			const uint32_t obj = ReadBe32(base, hVa + 0u);
			const uint32_t hgen = ReadBe32(base, hVa + 4u);
			const uint32_t hmagic = ReadBe32(base, hVa + 8u);
			if (hgen == sgen && hmagic == V304::kNusHandleMagic &&
			    AddrInHeapRange(obj, heapBase, heapEnd))
			{
				RecordBgmObjLocked(base, obj, heapBase, heapEnd);
				return true;
			}
			return false;
		}

		void ScanBgmPlayerSingletonLocked(const uint8_t* base, MemValidFn memValid, void* user,
		                                  uint32_t sgen, uint32_t heapBase, uint32_t heapEnd) noexcept
		{
			if (!base)
				return;
			if (m_observedBgmStreamVa != 0u)
				(void)ScanBgmStreamHandleLocked(base, memValid, user, m_observedBgmStreamVa, sgen, heapBase, heapEnd);
			if (!CheckMem(memValid, user, V304::kAppBgmPlayerHolderPtrVa, 4u))
				return;
			const uint32_t holderVa = ReadBe32(base, V304::kAppBgmPlayerHolderPtrVa);
			if (holderVa == 0u || !CheckMem(memValid, user, holderVa, 4u))
				return;
			const uint32_t bgmPlayerVa = ReadBe32(base, holderVa);
			const uint64_t stream64 = static_cast<uint64_t>(bgmPlayerVa) + V304::kAppBgmPlayerStreamOff;
			if (bgmPlayerVa == 0u || stream64 > UINT32_MAX)
				return;
			const uint32_t streamVa = static_cast<uint32_t>(stream64);
			if (ScanBgmStreamHandleLocked(base, memValid, user, streamVa, sgen, heapBase, heapEnd))
				m_observedBgmStreamVa = streamVa;
		}

		bool IsKnownBgmBankLocked(uint32_t bankObj) const noexcept
		{
			return m_bgmBanks.find(bankObj) != m_bgmBanks.end() ||
			       m_sessionBgmBanks.find(bankObj) != m_sessionBgmBanks.end();
		}

		bool IsKnownBgmObjLocked(uint32_t obj) const noexcept
		{
			return m_bgmObjs.find(obj) != m_bgmObjs.end() ||
			       m_sessionBgmObjs.find(obj) != m_sessionBgmObjs.end();
		}

		bool IsObjOwnedByBankLocked(const uint8_t* base, MemValidFn memValid, void* user,
		                            uint32_t obj, uint32_t bankObj, bool isBgmBank) const noexcept
		{
			if (obj == 0u || bankObj == 0u)
				return false;
			if (obj == bankObj)
				return true;
			if (const auto it = m_objToBank.find(obj); it != m_objToBank.end())
				return it->second == bankObj;
			if (isBgmBank && IsKnownBgmObjLocked(obj))
				return true;
			if (base && InHeapLocked(obj, V304::kNusSoundObjBankRefOff + 4u) &&
			    CheckMem(memValid, user, obj + V304::kNusSoundObjBankRefOff, 4u))
			{
				const uint32_t bankRef = ReadBe32(base, obj + V304::kNusSoundObjBankRefOff);
				if (InHeapLocked(bankRef, V304::kNusBankRefBankObjOff + 4u) &&
				    CheckMem(memValid, user, bankRef + V304::kNusBankRefBankObjOff, 4u) &&
				    ReadBe32(base, bankRef + V304::kNusBankRefBankObjOff) == bankObj)
				{
					return true;
				}
			}
			return false;
		}

		bool IsBgmTargetLocked(const uint8_t* base, MemValidFn memValid, void* user,
		                       uint32_t obj, bool isBankHandle) noexcept
		{
			if (IsKnownBgmObjLocked(obj) || IsKnownBgmBankLocked(obj))
				return true;
			if (base)
			{
				if (!isBankHandle)
				{
					ScanBgmPlayerSingletonLocked(base, memValid, user, m_sessionGen, m_heapBase, m_heapEnd);
					if (IsKnownBgmObjLocked(obj))
						return true;
				}
				if (m_bgmMgrVa != 0u)
				{
					if (isBankHandle)
					{
						ScanBgmManagerLocked(base, memValid, user, m_bgmMgrVa, m_sessionGen, m_heapBase, m_heapEnd);
						return IsKnownBgmBankLocked(obj);
					}
					const uint64_t curH64 = static_cast<uint64_t>(m_bgmMgrVa) + V304::kAppBgmCurrentHandleOff;
					if (curH64 <= UINT32_MAX && CheckMem(memValid, user, static_cast<uint32_t>(curH64), 12u))
					{
						const uint32_t curH = static_cast<uint32_t>(curH64);
						if (ReadBe32(base, curH + 0u) == obj &&
						    ReadBe32(base, curH + 4u) == m_sessionGen &&
						    ReadBe32(base, curH + 8u) == V304::kNusHandleMagic)
						{
							RecordBgmObjLocked(base, obj, m_heapBase, m_heapEnd);
							return true;
						}
					}
				}
			}
			return false;
		}
		static bool CheckMem(MemValidFn memValid, void* user, uint32_t addr, uint32_t size) noexcept
		{
			if (size == 0u || static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) > 0x100000000ULL)
				return false;
			return memValid == nullptr || memValid(addr, size, user);
		}

		bool InHeapLocked(uint32_t addr, uint32_t size = V304::kNusObjRefCountOff + 4u) const noexcept
		{
			if (m_heapEnd <= m_heapBase)
				return false;
			if (addr < m_heapBase || addr >= m_heapEnd)
				return false;
			if (static_cast<uint64_t>(addr) + static_cast<uint64_t>(size) > static_cast<uint64_t>(m_heapEnd))
				return false;
			return (addr & 3u) == 0u;
		}

		bool InExcludedRamLocked(uint32_t addr) const noexcept
		{
			return InExcludedRamRangeLocked(addr, static_cast<uint64_t>(addr) + 1ULL);
		}

		bool InExcludedRamRangeLocked(uint32_t addr, uint64_t end64) const noexcept
		{
			for (size_t i = 0; i < m_exclCount; ++i)
			{
				if (static_cast<uint64_t>(addr) >= static_cast<uint64_t>(m_exclBegin[i]) &&
				    end64 <= static_cast<uint64_t>(m_exclEnd[i]))
					return true;
			}
			return false;
		}

		// Returns true iff a Stop (bit 0) or KeyOff (bit 1) has already been executed on guest
		// for obj (i.e. set in m_stoppedMask and no longer waiting unexecuted in m_pendingStops).
		bool HasExecutedStopLocked(uint32_t obj) const noexcept
		{
			const auto smIt = m_stoppedMask.find(obj);
			if (smIt == m_stoppedMask.end())
				return false;
			const uint8_t masked = static_cast<uint8_t>(smIt->second & 3u);
			if (masked == 0u)
				return false;
			uint8_t pendingStopBits = 0u;
			for (const PendingStopCmd& cmd : m_pendingStops)
			{
				if (cmd.objPtr == obj && !cmd.isPause)
					pendingStopBits |= (cmd.isKeyOff ? 2u : 1u);
			}
			return (masked & static_cast<uint8_t>(~pendingStopBits)) != 0u;
		}

		bool IsExcludedThreadLocked(uint32_t threadVa) const noexcept
		{
			if (threadVa == 0u)
				return false;
			for (size_t i = 0; i < m_excludedThreadsCount; ++i)
			{
				if (m_excludedThreads[i] == threadVa)
					return true;
			}
			return false;
		}

		bool NusGenValidLocked(const uint8_t* base, MemValidFn memValid, void* user) const noexcept
		{
			if (!base)
				return false;
			if (!CheckMem(memValid, user, V304::kNusInitializedVa, 1u) ||
			    !CheckMem(memValid, user, V304::kNusSessionGenVa, 4u))
				return false;
			return base[V304::kNusInitializedVa] != 0u &&
			       ReadBe32(base, V304::kNusSessionGenVa) == m_sessionGen;
		}

		void AtomicAddRefLocked(uint8_t* base, uint32_t obj, int32_t delta) const noexcept
		{
			const uint32_t addr = obj + V304::kNusObjRefCountOff;
			if (m_writePrep)
				m_writePrep(addr, 4u, m_writePrepUser);
			AtomicAddBe32(base, addr, delta);
		}

		void AcquirePinRefLocked(uint8_t* base, uint32_t obj, bool genOk) noexcept
		{
			uint32_t& cnt = m_pinRefs[obj];
			if (cnt == 0u)
			{
				if (genOk && base && InHeapLocked(obj))
					AtomicAddRefLocked(base, obj, +1);
				++m_stats.pinsAcquired;
				m_stats.pinsActive = m_pinRefs.size() + m_postMatchPinRefs.size();
			}
			++cnt;
		}

		void ReleasePinRefLocked(uint8_t* base, uint32_t obj, bool genOk) noexcept
		{
			ReleasePinRefsAndApplyDeltaLocked(base, obj, 1u, 0, genOk);
		}

		// Releases `pinCount` logical pins on `obj` and applies `refDelta` to guest obj+0x18
		// in ONE single atomic add so obj+0x18 transitions directly from pre-rollback count
		// to post-rollback count with zero transient dips to 0 (prevents GC race on multi-frame
		// BeforeRestore sequences like F:+1, F+1:-2).
		void ReleasePinRefsAndApplyDeltaLocked(uint8_t* base, uint32_t obj,
		                                       uint32_t pinCount, int32_t refDelta,
		                                       bool genOk) noexcept
		{
			bool dropGuestPin = false;
			if (pinCount > 0u)
			{
				const auto it = m_pinRefs.find(obj);
				if (it != m_pinRefs.end())
				{
					if (it->second > pinCount)
					{
						it->second -= pinCount;
					}
					else
					{
						m_pinRefs.erase(it);
						m_stoppedMask.erase(obj);
						dropGuestPin = true;
						++m_stats.pinsReleased;
						m_stats.pinsActive = m_pinRefs.size() + m_postMatchPinRefs.size();
					}
				}
			}
			const int32_t net = refDelta + (dropGuestPin ? -1 : 0);
			if (net != 0 && genOk && base && InHeapLocked(obj))
				AtomicAddRefLocked(base, obj, net);
		}

		void AddDeltaLocked(uint8_t* base, uint32_t obj, int32_t diff, bool genOk) noexcept
		{
			if (diff == 0)
				return;
			auto& fmap = m_deltas[m_curFrame];
			const auto it = fmap.find(obj);
			if (it == fmap.end())
			{
				AcquirePinRefLocked(base, obj, genOk);
				fmap.emplace(obj, diff);
			}
			else
			{
				it->second += diff;
				if (it->second == 0)
				{
					fmap.erase(it);
					ReleasePinRefLocked(base, obj, genOk);
				}
			}
			if (fmap.empty())
				m_deltas.erase(m_curFrame);
		}

		void PromoteDeferredBgmLocked(uint8_t* base, int32_t upToFrame) noexcept
		{
			for (auto it = m_deferredBgmStops.begin(); it != m_deferredBgmStops.end() && it->first <= upToFrame;)
			{
				for (const PendingStopCmd& cmd : it->second)
				{
					const uint8_t bit = cmd.isPause ? 4u : (cmd.isKeyOff ? 2u : 1u);
					auto smIt = m_stoppedMask.find(cmd.objPtr);
					if (smIt != m_stoppedMask.end() && (smIt->second & bit) != 0u)
					{
						ReleasePinRefLocked(base, cmd.objPtr, true);
					}
					else
					{
						m_stoppedMask[cmd.objPtr] |= bit;
						m_pendingStops.push_back(cmd);
						++m_stats.bgmStopsExecuted;
					}
				}
				it = m_deferredBgmStops.erase(it);
			}

			for (auto it = m_deferredBgmBankUnloads.begin(); it != m_deferredBgmBankUnloads.end() && it->first <= upToFrame;)
			{
				for (uint32_t bankImpl : it->second)
				{
					m_pendingBankUnloads.push_back(bankImpl);
					++m_stats.bgmBankUnloadsExecuted;
				}
				it = m_deferredBgmBankUnloads.erase(it);
			}

			for (auto it = m_speculativeBgmVolBaselines.begin(); it != m_speculativeBgmVolBaselines.end() && it->first <= upToFrame;)
			{
				for (const SpeculativeVolBaseline& b : it->second)
					ReleasePinRefLocked(base, b.objPtr, true);
				it = m_speculativeBgmVolBaselines.erase(it);
			}

			for (auto it = m_deferredBgmVolFades.begin(); it != m_deferredBgmVolFades.end() && it->first <= upToFrame;)
			{
				for (const PendingVolCmd& cmd : it->second)
				{
					if (upToFrame == INT32_MAX)
					{
						// Match end: drop deferred silent fade pins cleanly (BGM stops handle teardown).
						ReleasePinRefLocked(base, cmd.objPtr, true);
					}
					else
					{
						m_pendingVolCmds.push_back(cmd);
						++m_stats.bgmVolFadesExecuted;
					}
				}
				it = m_deferredBgmVolFades.erase(it);
			}
		}

		void CancelDeferredBgmVolFadesForObjLocked(uint8_t* base, uint32_t obj) noexcept
		{
			for (auto it = m_deferredBgmVolFades.begin(); it != m_deferredBgmVolFades.end() && it->first <= m_curFrame;)
			{
				auto& vec = it->second;
				size_t keep = 0u;
				for (size_t i = 0u; i < vec.size(); ++i)
				{
					if (vec[i].objPtr == obj)
						ReleasePinRefLocked(base, vec[i].objPtr, true);
					else
						vec[keep++] = vec[i];
				}
				vec.resize(keep);
				if (vec.empty())
					it = m_deferredBgmVolFades.erase(it);
				else
					++it;
			}
			if (!m_pendingVolCmds.empty())
			{
				size_t keep = 0u;
				for (size_t i = 0u; i < m_pendingVolCmds.size(); ++i)
				{
					if (m_pendingVolCmds[i].objPtr == obj && !m_pendingVolCmds[i].isRestore)
						ReleasePinRefLocked(base, m_pendingVolCmds[i].objPtr, true);
					else
						m_pendingVolCmds[keep++] = m_pendingVolCmds[i];
				}
				m_pendingVolCmds.resize(keep);
			}
		}

		size_t CancelDeferredBgmStopsForObjLocked(uint8_t* base, uint32_t obj, bool onlyPause) noexcept
		{
			size_t cancelledCount = 0u;
			for (auto it = m_deferredBgmStops.begin(); it != m_deferredBgmStops.end() && it->first <= m_curFrame;)
			{
				auto& vec = it->second;
				size_t keep = 0u;
				for (size_t i = 0u; i < vec.size(); ++i)
				{
					const bool matches = (vec[i].objPtr == obj) && (!onlyPause || vec[i].isPause);
					if (matches)
					{
						ReleasePinRefLocked(base, vec[i].objPtr, true);
						++cancelledCount;
					}
					else
					{
						vec[keep++] = vec[i];
					}
				}
				vec.resize(keep);
				if (vec.empty())
					it = m_deferredBgmStops.erase(it);
				else
					++it;
			}

			// Also scrub matching promoted BGM commands still waiting in m_pendingStops before
			// DrainPendingStops executes them on the guest (prevents stale promoted Pause(1)
			// from firing AFTER Pause(0) unpause and leaving BGM permanently paused).
			if (!m_pendingStops.empty())
			{
				size_t keep = 0u;
				uint8_t clearedBits = 0u;
				for (size_t i = 0u; i < m_pendingStops.size(); ++i)
				{
					const PendingStopCmd& cmd = m_pendingStops[i];
					const bool matches = (cmd.objPtr == obj) &&
					                     (onlyPause ? cmd.isPause : (cmd.isDeferredBgm || cmd.isPause));
					if (matches)
					{
						clearedBits |= cmd.isPause ? 4u : (cmd.isKeyOff ? 2u : 1u);
						if (cmd.isDeferredBgm && m_stats.bgmStopsExecuted > 0u)
							--m_stats.bgmStopsExecuted;
						ReleasePinRefLocked(base, cmd.objPtr, true);
						++cancelledCount;
					}
					else
					{
						m_pendingStops[keep++] = cmd;
					}
				}
				m_pendingStops.resize(keep);
				if (clearedBits != 0u)
				{
					if (auto smIt = m_stoppedMask.find(obj); smIt != m_stoppedMask.end())
						smIt->second &= static_cast<uint8_t>(~clearedBits);
				}
			}
			return cancelledCount;
		}

		void AcquirePostMatchPinLocked(uint8_t* base, uint32_t obj,
		                               uint32_t sessionGen, uint32_t heapBase, uint32_t heapEnd) noexcept
		{
			m_postMatchPinSessionGen = sessionGen;
			m_postMatchPinHeapBase = heapBase;
			m_postMatchPinHeapEnd = heapEnd;
			uint32_t& cnt = m_postMatchPinRefs[obj];
			if (cnt == 0u)
			{
				if (base && AddrInHeapRange(obj, heapBase, heapEnd))
					AtomicAddRefLocked(base, obj, +1);
				++m_stats.pinsAcquired;
			}
			++cnt;
			m_stats.pinsActive = m_pinRefs.size() + m_postMatchPinRefs.size();
		}

		void ReleasePostMatchPinOneLocked(uint8_t* base, uint32_t obj, bool genOk,
		                                  uint32_t heapBase, uint32_t heapEnd) noexcept
		{
			const auto it = m_postMatchPinRefs.find(obj);
			if (it == m_postMatchPinRefs.end())
				return;
			if (it->second > 1u)
			{
				--it->second;
				return;
			}
			m_postMatchPinRefs.erase(it);
			if (genOk && base && AddrInHeapRange(obj, heapBase, heapEnd) &&
			    ReadBe32(base, obj + V304::kNusObjRefCountOff) > 0u)
				AtomicAddRefLocked(base, obj, -1);
			++m_stats.pinsReleased;
			m_stats.pinsActive = m_pinRefs.size() + m_postMatchPinRefs.size();
		}

		void ReleaseAllPostMatchPinsLocked(uint8_t* base, MemValidFn memValid, void* user) noexcept
		{
			if (!m_postMatchPinRefs.empty())
			{
				const bool genOk =
					base != nullptr && m_postMatchPinSessionGen != 0u &&
					m_postMatchPinHeapEnd > m_postMatchPinHeapBase &&
					CheckMem(memValid, user, V304::kNusSessionGenVa, 4u) &&
					ReadBe32(base, V304::kNusSessionGenVa) == m_postMatchPinSessionGen;
				for (const auto& [obj, cnt] : m_postMatchPinRefs)
				{
					if (cnt > 0u && genOk && AddrInHeapRange(obj, m_postMatchPinHeapBase, m_postMatchPinHeapEnd) &&
					    ReadBe32(base, obj + V304::kNusObjRefCountOff) > 0u)
						AtomicAddRefLocked(base, obj, -1);
					++m_stats.pinsReleased;
				}
				m_postMatchPinRefs.clear();
			}
			m_postMatchPinSessionGen = 0u;
			m_postMatchPinHeapBase = 0u;
			m_postMatchPinHeapEnd = 0u;
			m_stats.pinsActive = m_pinRefs.size() + m_postMatchPinRefs.size();
		}

		void ClearTrackingLocked(uint8_t* base, MemValidFn /*memValid*/, void* /*user*/, bool releaseGuestPins) noexcept
		{
			if (releaseGuestPins && base)
			{
				for (const auto& [obj, cnt] : m_pinRefs)
				{
					if (cnt > 0u && InHeapLocked(obj))
						AtomicAddRefLocked(base, obj, -1);
					++m_stats.pinsReleased;
				}
			}
			m_pinRefs.clear();
			m_deltas.clear();
			m_history.clear();
			m_bgmStreamHistory.clear();
			m_rescuedBgmStreams.clear();
			m_bgmImmediateStoppedObjs.clear();
			m_bgmKeyOnObjs.clear();
			m_lastInBgmPlayStoppedObj = 0u;
			m_deferredBgmStops.clear();
			m_deferredBgmVolFades.clear();
			m_speculativeBgmVolBaselines.clear();
			m_deferredBgmBankUnloads.clear();
			m_stoppedMask.clear();
			m_bgmBanks.clear();
			m_bgmObjs.clear();
			m_objToBank.clear();
			m_stats.pinsActive = m_pinRefs.size() + m_postMatchPinRefs.size();
		}

		mutable std::mutex m_mtx;
		WritePrepFn m_writePrep = nullptr;
		void* m_writePrepUser = nullptr;
		std::atomic<bool> m_activeAtomic{ false };
		bool m_hooksVerified = false;
		bool m_active = false;
		bool m_matchEndConfirmed = false;
		uint32_t m_sessionGen = 0u;
		uint32_t m_sessionGenObserved = 0u;
		uint32_t m_bgmMgrVa = 0u;
		uint32_t m_observedBgmStreamVa = 0u;
		uint32_t m_lastInBgmPlayStoppedObj = 0u;
		uint32_t m_heapBase = 0u;
		uint32_t m_heapEnd = 0u;
		uint32_t m_bnfaThreadVa = 0u;
		static constexpr size_t kMaxExcludedRawSpans = 16u;
		std::array<uint32_t, kMaxExcludedRawSpans> m_exclBegin{};
		std::array<uint32_t, kMaxExcludedRawSpans> m_exclEnd{};
		size_t m_exclCount = 0u;
		std::array<uint32_t, 4> m_excludedThreads{};
		size_t m_excludedThreadsCount = 0u;

		int32_t m_curFrame = 0;
		int32_t m_lastConfirmedFrame = -1;
		bool m_curIsResim = false;
		bool m_inFrame = false;

		std::map<int32_t, std::unordered_map<uint32_t, int32_t>> m_deltas;
		std::map<int32_t, std::vector<SoundEntry>> m_history;
		std::map<int32_t, std::vector<BgmStreamEntry>> m_bgmStreamHistory;
		std::unordered_map<uint32_t, RescuedBgmStream> m_rescuedBgmStreams;
		std::unordered_set<uint32_t> m_bgmImmediateStoppedObjs;
		std::unordered_set<uint32_t> m_bgmKeyOnObjs;
		struct SpeculativeVolBaseline
		{
			uint32_t objPtr = 0u;
			float prevTotalDb = 0.0f;
		};

		struct BgmLoopGuard
		{
			bool initialized = false;
			uint32_t objPtr = 0u;
			uint32_t realLastPos = 0u;
			uint32_t realLoopCount = 0u;
		};

		std::map<int32_t, std::vector<PendingStopCmd>> m_deferredBgmStops;
		std::map<int32_t, std::vector<PendingVolCmd>> m_deferredBgmVolFades;
		std::map<int32_t, std::vector<SpeculativeVolBaseline>> m_speculativeBgmVolBaselines;
		std::map<int32_t, std::vector<uint32_t>> m_deferredBgmBankUnloads;
		std::unordered_map<uint32_t, uint32_t> m_pinRefs;
		std::unordered_map<uint32_t, uint8_t> m_stoppedMask; // bit 0 = Stop, bit 1 = KeyOff, bit 2 = Pause
		std::unordered_set<uint32_t> m_bgmBanks;
		std::unordered_set<uint32_t> m_bgmObjs;
		std::unordered_set<uint32_t> m_sessionBgmBanks;
		std::unordered_set<uint32_t> m_sessionBgmObjs;
		std::unordered_map<uint32_t, uint32_t> m_objToBank;
		std::vector<PendingStopCmd> m_pendingStops;
		std::vector<PendingVolCmd> m_pendingVolCmds;
		std::vector<uint32_t> m_pendingBankUnloads;
		std::vector<uint32_t> m_redirectedStreamHandles;
		BgmLoopGuard m_loopGuard{};
		std::atomic<bool> m_hasPostMatchPendingAtomic{ false };
		uint32_t m_postMatchSessionGen = 0u;
		uint32_t m_postMatchHeapBase = 0u;
		uint32_t m_postMatchHeapEnd = 0u;
		std::vector<PendingStopCmd> m_postMatchPendingStops;
		std::vector<uint32_t> m_postMatchPendingBankUnloads;
		std::unordered_map<uint32_t, uint32_t> m_postMatchPinRefs;
		uint32_t m_postMatchPinSessionGen = 0u;
		uint32_t m_postMatchPinHeapBase = 0u;
		uint32_t m_postMatchPinHeapEnd = 0u;

		Stats m_stats{};
	};
} // namespace Smash4AudioRollback
