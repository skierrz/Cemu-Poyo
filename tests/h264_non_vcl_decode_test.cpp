// Red-before-fix / green-after-fix regression test for #479:
// H264AVCDecoder::Decode() must NEVER trap with a Release cemu_assert (0x80000003)
// when ih264d_api_function(IVD_CMD_VIDEO_DECODE) returns status == 0 with
// u4_frame_decoded_flag == 0 (e.g. non-VCL SPS/PPS/SEI/AUD/EOSEQ access unit or
// header-only AU), and must NEVER leak m_decodedSliceArray slots or deadlock
// H264DECExecute()'s OSWaitEvent / GetFrameOutputIfReady loop.
//
// Compiles and executes the real src/Cafe/OS/libs/h264_avc/H264DecBackendAVC.cpp
// linked against the real ih264d library on minimal synthetic Annex-B bitstreams
// (zero game data).

#include "Common/precompiled.h"
#include "Cafe/OS/libs/h264_avc/H264DecInternal.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

// ---- Minimal runtime stubs required to link H264DecBackendAVC.cpp + ih264d ----

uint64 s_loggingFlagMask = 0;

bool cemuLog_log(LogType /*type*/, std::string_view /*text*/) { return false; }

namespace Rollback
{
	bool IsActive() { return false; }
	void EnsureWritable(void* /*ptr*/, size_t /*size*/) {}
}

namespace H264
{
	bool H264_IsBotW() { return false; }
	H264DecoderBackend* CreateAVCDecoder();
}

namespace
{
	struct HostEventState
	{
		std::mutex mtx;
		std::condition_variable cv;
		bool signaled = false;
		bool autoReset = true;
	};

	std::mutex g_eventMapMtx;
	std::unordered_map<coreinit::OSEvent*, std::unique_ptr<HostEventState>> g_eventMap;

	HostEventState* LookupEvent(coreinit::OSEvent* evt)
	{
		std::lock_guard lk(g_eventMapMtx);
		auto it = g_eventMap.find(evt);
		return (it != g_eventMap.end()) ? it->second.get() : nullptr;
	}

	bool WaitEventFor(coreinit::OSEvent* evt, std::chrono::milliseconds timeout)
	{
		HostEventState* st = LookupEvent(evt);
		if (!st)
			return false;
		std::unique_lock lk(st->mtx);
		const bool ok = st->cv.wait_for(lk, timeout, [&] { return st->signaled; });
		if (ok && st->autoReset)
			st->signaled = false;
		return ok;
	}
}

namespace coreinit
{
	void* OSAllocFromSystem(uint32 size, uint32 alignment)
	{
		const size_t align = std::max<size_t>(alignment, alignof(std::max_align_t));
		void* ptr = nullptr;
#ifdef _WIN32
		ptr = _aligned_malloc(size, align);
#else
		if (posix_memalign(&ptr, align, size) != 0)
			ptr = nullptr;
#endif
		if (ptr)
			std::memset(ptr, 0, size);
		return ptr;
	}

	void OSFreeToSystem(void* ptr)
	{
		if (!ptr)
			return;
		{
			std::lock_guard lk(g_eventMapMtx);
			g_eventMap.erase(reinterpret_cast<OSEvent*>(ptr));
		}
#ifdef _WIN32
		_aligned_free(ptr);
#else
		free(ptr);
#endif
	}

	void OSInitEvent(OSEvent* event, OSEvent::EVENT_STATE initialState, OSEvent::EVENT_MODE mode)
	{
		std::lock_guard lk(g_eventMapMtx);
		auto st = std::make_unique<HostEventState>();
		st->signaled = (initialState == OSEvent::EVENT_STATE::STATE_SIGNALED);
		st->autoReset = (mode == OSEvent::EVENT_MODE::MODE_AUTO);
		g_eventMap[event] = std::move(st);
	}

	void OSSignalEvent(OSEvent* event)
	{
		HostEventState* st = LookupEvent(event);
		if (!st)
			return;
		{
			std::lock_guard lk(st->mtx);
			st->signaled = true;
		}
		st->cv.notify_all();
	}

	void OSWaitEvent(OSEvent* event)
	{
		(void)WaitEventFor(event, std::chrono::seconds(5));
	}

	void OSSleepTicks(uint64 /*ticks*/) {}
}

namespace
{
	int g_failures = 0;

#define H264_CHECK(cond)                                                                                   \
	do                                                                                                     \
	{                                                                                                      \
		if (!(cond))                                                                                       \
		{                                                                                                  \
			std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
			++g_failures;                                                                                  \
		}                                                                                                  \
	} while (0)

	// Minimal H.264 Annex-B bit writer (RBSP + 0x000003 emulation prevention).
	class BitWriter
	{
	  public:
		void PutBit(uint32_t b)
		{
			m_cur = static_cast<uint8_t>((m_cur << 1) | (b & 1u));
			if (++m_bits == 8)
			{
				m_rbsp.push_back(m_cur);
				m_cur = 0;
				m_bits = 0;
			}
		}

		void PutBits(uint32_t val, int count)
		{
			for (int i = count - 1; i >= 0; --i)
				PutBit((val >> i) & 1u);
		}

		void PutUE(uint32_t val)
		{
			const uint32_t codeNum = val + 1u;
			int len = 0;
			for (uint32_t tmp = codeNum; tmp > 0u; tmp >>= 1)
				++len;
			for (int i = 0; i < len - 1; ++i)
				PutBit(0u);
			PutBits(codeNum, len);
		}

		void PutSE(int32_t val)
		{
			const uint32_t codeNum = (val <= 0)
				? static_cast<uint32_t>(-2 * val)
				: static_cast<uint32_t>(2 * val - 1);
			PutUE(codeNum);
		}

		void AlignZero()
		{
			while (m_bits != 0)
				PutBit(0u);
		}

		void PutRawByteAligned(uint8_t b)
		{
			AlignZero();
			m_rbsp.push_back(b);
		}

		void FinishRbsp()
		{
			PutBit(1u);
			AlignZero();
		}

		std::vector<uint8_t> ToAnnexBNal(uint8_t nalHeader) const
		{
			std::vector<uint8_t> out;
			out.reserve(m_rbsp.size() + 16u);
			out.push_back(0x00u);
			out.push_back(0x00u);
			out.push_back(0x00u);
			out.push_back(0x01u);
			out.push_back(nalHeader);
			int zeroCount = 0;
			for (uint8_t b : m_rbsp)
			{
				if (zeroCount == 2 && b <= 3u)
				{
					out.push_back(0x03u);
					zeroCount = 0;
				}
				out.push_back(b);
				zeroCount = (b == 0u) ? (zeroCount + 1) : 0;
			}
			return out;
		}

	  private:
		std::vector<uint8_t> m_rbsp;
		uint8_t m_cur = 0u;
		int m_bits = 0;
	};

	// Synthetic 64x64 (4x4 MBs) Constrained Baseline Level 1.0 SPS.
	std::vector<uint8_t> MakeSps64x64()
	{
		BitWriter w;
		w.PutBits(66u, 8);   // profile_idc = Baseline
		w.PutBits(0xC0u, 8); // constraint_set0/1
		w.PutBits(10u, 8);   // level_idc = 1.0
		w.PutUE(0u);         // seq_parameter_set_id
		w.PutUE(0u);         // log2_max_frame_num_minus4
		w.PutUE(0u);         // pic_order_cnt_type
		w.PutUE(0u);         // log2_max_pic_order_cnt_lsb_minus4
		w.PutUE(1u);         // max_num_ref_frames
		w.PutBit(0u);        // gaps_in_frame_num_value_allowed_flag
		w.PutUE(3u);         // pic_width_in_mbs_minus1 = 3 -> 64 px
		w.PutUE(3u);         // pic_height_in_map_units_minus1 = 3 -> 64 px
		w.PutBit(1u);        // frame_mbs_only_flag
		w.PutBit(0u);        // direct_8x8_inference_flag
		w.PutBit(0u);        // frame_cropping_flag
		w.PutBit(0u);        // vui_parameters_present_flag
		w.FinishRbsp();
		return w.ToAnnexBNal(0x67u);
	}

	// Synthetic Constrained Baseline CAVLC PPS.
	std::vector<uint8_t> MakePps()
	{
		BitWriter w;
		w.PutUE(0u);  // pic_parameter_set_id
		w.PutUE(0u);  // seq_parameter_set_id
		w.PutBit(0u); // entropy_coding_mode_flag = CAVLC
		w.PutBit(0u); // bottom_field_pic_order_in_frame_present_flag
		w.PutUE(0u);  // num_slice_groups_minus1
		w.PutUE(0u);  // num_ref_idx_l0_default_active_minus1
		w.PutUE(0u);  // num_ref_idx_l1_default_active_minus1
		w.PutBit(0u); // weighted_pred_flag
		w.PutBits(0u, 2); // weighted_bipred_idc
		w.PutSE(0);   // pic_init_qp_minus26
		w.PutSE(0);   // pic_init_qs_minus26
		w.PutSE(0);   // chroma_qp_index_offset
		w.PutBit(0u); // deblocking_filter_control_present_flag
		w.PutBit(0u); // constrained_intra_pred_flag
		w.PutBit(0u); // redundant_pic_cnt_present_flag
		w.FinishRbsp();
		return w.ToAnnexBNal(0x68u);
	}

	// Synthetic 64x64 IDR slice composed of 16 I_PCM macroblocks (zero residual tables required).
	std::vector<uint8_t> MakeIdrSlice64x64(uint32_t idrPicId, uint8_t lumaFill)
	{
		BitWriter w;
		w.PutUE(0u);        // first_mb_in_slice
		w.PutUE(7u);        // slice_type = 7 (all-I)
		w.PutUE(0u);        // pic_parameter_set_id
		w.PutBits(0u, 4);   // frame_num (4 bits)
		w.PutUE(idrPicId);  // idr_pic_id
		w.PutBits(0u, 4);   // pic_order_cnt_lsb (4 bits)
		w.PutBit(0u);       // no_output_of_prior_pics_flag
		w.PutBit(0u);       // long_term_reference_flag
		w.PutSE(0);         // slice_qp_delta
		for (int mb = 0; mb < 16; ++mb)
		{
			w.PutUE(25u); // I_PCM in I-slice
			w.AlignZero();
			for (int i = 0; i < 256; ++i)
				w.PutRawByteAligned(lumaFill);
			for (int i = 0; i < 128; ++i)
				w.PutRawByteAligned(0x80u);
		}
		w.FinishRbsp();
		return w.ToAnnexBNal(0x65u);
	}

	std::vector<uint8_t> MakeAudNal()
	{
		return { 0x00u, 0x00u, 0x00u, 0x01u, 0x09u, 0xF0u };
	}

	std::vector<uint8_t> MakeSeiNal()
	{
		// SEI buffering/user-data payload (NAL type 6), zero VCL slices.
		return { 0x00u, 0x00u, 0x00u, 0x01u, 0x06u, 0x05u, 0x02u, 0xAAu, 0x55u, 0x80u };
	}

	std::vector<uint8_t> MakeEoseqNal()
	{
		return { 0x00u, 0x00u, 0x00u, 0x01u, 0x0Au };
	}

	std::vector<uint8_t> Concat(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
	{
		std::vector<uint8_t> out = a;
		out.insert(out.end(), b.begin(), b.end());
		return out;
	}

	// Emulates H264DECExecute()'s wait loop with a bounded timeout so any deadlock fails fast.
	bool WaitForOneOutput(H264::H264DecoderBackend& dec, H264::H264DecoderBackend::DecodeResult& out)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (dec.GetFrameOutputIfReady(out))
				return true;
			const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
				deadline - std::chrono::steady_clock::now());
			if (remaining.count() <= 0)
				break;
			(void)WaitEventFor(&dec.GetFrameOutputEvent(), std::min(remaining, std::chrono::milliseconds(50)));
		}
		return dec.GetFrameOutputIfReady(out);
	}

	void RunScenario(bool isBufferedMode)
	{
		std::unique_ptr<H264::H264DecoderBackend> dec(H264::CreateAVCDecoder());
		H264_CHECK(dec != nullptr);
		dec->Init(isBufferedMode);

		const auto sps = MakeSps64x64();
		const auto pps = MakePps();
		const auto spsPps = Concat(sps, pps);
		const auto aud = MakeAudNal();
		const auto sei = MakeSeiNal();
		const auto eoseq = MakeEoseqNal();

		// Allocate output YUV buffer (outputStride = 256, height = 64 -> 256*64 + 256*32 = 24576 bytes).
		std::vector<uint8_t> yuvOut(256u * 96u, 0u);

		const uint32_t numFramesToBuffer = isBufferedMode ? 5u : 0u;
		uint32_t numFramesInFlight = 0u;
		uint32_t realFramesCompleted = 0u;
		uint32_t noFrameCompletions = 0u;

		auto feedAndDrain = [&](const std::vector<uint8_t>& au, double ts) {
			std::vector<uint8_t> buf = au;
			dec->QueueForDecode(buf.data(), static_cast<uint32>(buf.size()), ts, yuvOut.data());
			numFramesInFlight++;
			if (numFramesInFlight > numFramesToBuffer)
			{
				numFramesInFlight--;
				H264::H264DecoderBackend::DecodeResult res{};
				const bool got = WaitForOneOutput(*dec, res);
				H264_CHECK(got);
				if (got)
				{
					H264_CHECK(res.isDecoded);
					if (res.hasFrame)
					{
						H264_CHECK(res.frameWidth == 64);
						H264_CHECK(res.frameHeight == 64);
						realFramesCompleted++;
					}
					else
					{
						noFrameCompletions++;
					}
				}
			}
		};

		// 1. Header-only first access unit (SPS + PPS with zero VCL slice bytes left after DetermineBufferSizes).
		feedAndDrain(spsPps, 1.0);

		// 2. Feed 48 total access units (> 32-slot m_decodedSliceArray capacity) interleaving valid IDR frames
		//    with non-VCL AUD / SEI / SPS / PPS / EOSEQ access units where ih264d returns status == 0 and
		//    u4_frame_decoded_flag == 0. Before the fix, the very first non-VCL unit traps on
		//    cemu_assert(s_dec_op.u4_frame_decoded_flag) (0x80000003) and leaks slots / deadlocks!
		uint32_t idrCount = 0u;
		uint32_t nonVclCount = 1u; // header-only first AU above
		for (int i = 0; i < 48; ++i)
		{
			if ((i % 3) == 0)
			{
				const auto idr = MakeIdrSlice64x64(idrCount, static_cast<uint8_t>(0x40u + (idrCount & 0x3Fu)));
				feedAndDrain(idr, 10.0 + static_cast<double>(i));
				idrCount++;
			}
			else if ((i % 3) == 1)
			{
				feedAndDrain((i % 2 == 0) ? aud : sei, 10.0 + static_cast<double>(i));
				nonVclCount++;
			}
			else
			{
				feedAndDrain((i % 6 == 2) ? spsPps : eoseq, 10.0 + static_cast<double>(i));
				nonVclCount++;
			}
		}

		// 3. Flush (mirroring H264DECEnd) and verify all remaining in-flight frames drain cleanly
		//    with numFramesInFlight == 0 and zero leaked m_decodedSliceArray slots.
		dec->QueueFlush();
		H264_CHECK(WaitEventFor(&dec->GetFlushEvent(), std::chrono::seconds(2)));
		while (true)
		{
			H264::H264DecoderBackend::DecodeResult res{};
			if (!dec->GetFrameOutputIfReady(res))
				break;
			H264_CHECK(res.isDecoded);
			if (res.hasFrame)
				realFramesCompleted++;
			else
				noFrameCompletions++;
			H264_CHECK(numFramesInFlight > 0u);
			if (numFramesInFlight > 0u)
				numFramesInFlight--;
		}

		H264_CHECK(numFramesInFlight == 0u);
		H264_CHECK(dec->UsedSliceCount() == 0u);
		H264_CHECK(realFramesCompleted == idrCount);
		H264_CHECK(noFrameCompletions == nonVclCount);
		std::printf("[OK] RunScenario(buffered=%d): idr=%u/%u nonVcl=%u/%u remainingInFlight=%u\n",
			isBufferedMode ? 1 : 0, realFramesCompleted, idrCount, noFrameCompletions, nonVclCount, numFramesInFlight);
	}

	void RunDetermineBufferSizesFailureScenario()
	{
		// Verify that feeding non-SPS junk before buffer setup neither crashes nor deadlocks/leaks slots.
		std::unique_ptr<H264::H264DecoderBackend> dec(H264::CreateAVCDecoder());
		dec->Init(/*isBufferedMode=*/false);

		std::vector<uint8_t> yuvOut(256u * 96u, 0u);
		const auto aud = MakeAudNal();
		for (int i = 0; i < 40; ++i)
		{
			std::vector<uint8_t> buf = aud;
			dec->QueueForDecode(buf.data(), static_cast<uint32>(buf.size()), static_cast<double>(i), yuvOut.data());
			H264::H264DecoderBackend::DecodeResult res{};
			const bool got = WaitForOneOutput(*dec, res);
			H264_CHECK(got);
			if (got)
			{
				H264_CHECK(res.isDecoded);
				H264_CHECK(!res.hasFrame);
			}
		}

		// After failed header probes, a real SPS+PPS+IDR must still decode normally.
		const auto firstFrame = Concat(Concat(MakeSps64x64(), MakePps()), MakeIdrSlice64x64(0u, 0x70u));
		std::vector<uint8_t> buf = firstFrame;
		dec->QueueForDecode(buf.data(), static_cast<uint32>(buf.size()), 100.0, yuvOut.data());
		H264::H264DecoderBackend::DecodeResult res{};
		const bool got = WaitForOneOutput(*dec, res);
		H264_CHECK(got);
		if (got)
		{
			H264_CHECK(res.isDecoded);
			H264_CHECK(res.hasFrame);
			H264_CHECK(res.frameWidth == 64);
			H264_CHECK(res.frameHeight == 64);
		}
		H264_CHECK(dec->UsedSliceCount() == 0u);
		std::printf("[OK] RunDetermineBufferSizesFailureScenario\n");
	}
}

int main()
{
	RunScenario(/*isBufferedMode=*/false);
	RunScenario(/*isBufferedMode=*/true);
	RunDetermineBufferSizesFailureScenario();

	if (g_failures > 0)
	{
		std::fprintf(stderr, "FAILED (%d assertion failures)\n", g_failures);
		return 1;
	}
	std::printf("ALL CemuH264NonVclDecodeTest SUITES PASSED!\n");
	return 0;
}
