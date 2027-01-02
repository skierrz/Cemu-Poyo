// SPDX-License-Identifier: GPL-3.0-or-later
// Regression, WASAPI-oracle invariant, and concurrent stress tests for
// CubebStreamLifecycle and CubebAPI error-state recovery (#602/#603).

#include "audio/CubebStreamLifecycle.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace
{

int g_failures = 0;
std::map<std::string, uint64_t> g_reached;

void Check(bool cond, const char* expr, int line)
{
	if (!cond)
	{
		std::fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, line, expr);
		++g_failures;
	}
}

void Reached(const char* tag)
{
	g_reached[tag]++;
}

#define CUBEB_CHECK(expr) Check((expr), #expr, __LINE__)
#define CUBEB_REACHED(tag) Reached(tag)

// Faithful oracle mirroring dependencies/cubeb/src/cubeb_wasapi.cpp lifecycle
// invariants and fatal XASSERT conditions (lines 911, 2945, 2946, 2987, 3118).
struct FakeWasapiStream
{
	uint64_t id = 0;
	const void* devid = nullptr;
	bool output_client = true;
	bool thread_alive = false;
	bool shutdown_event = false;
	bool draining = false;
	bool destroyed = false;
	float volume = 1.0f;
	std::function<void(FakeWasapiStream*, int)> state_cb;
};

struct FakeWasapiBackend
{
	using StreamHandle = FakeWasapiStream*;
	using DeviceId = const void*;

	mutable std::mutex mutex;
	// Serializes render-thread callbacks against StopStream/DestroyStream,
	// faithfully modeling wasapi_stream_stop/destroy calling stop_and_join_render_thread().
	mutable std::mutex render_thread_mutex;
	bool default_device_available = true;
	bool preferred_device_available = true;
	const void* preferred_devid_token = reinterpret_cast<const void*>(0x1234);

	bool fail_init_invalid_format = false;
	bool fail_next_start_invalidated = false; // simulates stream_start_one_side closing output_client without state_cb(ERROR)
	bool fail_next_stop_leave_thread = false; // simulates output_client->Stop() failing before stop_and_join_render_thread
	bool inject_error_before_started_cb = false; // simulates render thread erroring before wasapi_stream_start fires STARTED
	bool allow_assert_recording = false; // when true, records fatal asserts instead of failing immediately (for negative bug-oracle check)

	uint64_t next_id = 1;
	uint64_t init_calls = 0;
	uint64_t init_successes = 0;
	uint64_t start_calls = 0;
	uint64_t stop_calls = 0;
	uint64_t destroy_calls = 0;
	uint64_t volume_calls = 0;
	uint64_t fatal_xassert_2945_hits = 0; // XASSERT(stm && !stm->thread && !stm->shutdown_event)
	uint64_t fatal_xassert_2946_hits = 0; // XASSERT(stm->output_client || stm->input_client)
	uint64_t fatal_xassert_draining_hits = 0; // XASSERT(!stm->draining)
	uint64_t uaf_or_null_hits = 0;

	std::vector<std::unique_ptr<FakeWasapiStream>> owned_streams;
	std::vector<std::string> logs;
	std::function<void(FakeWasapiStream*, int)> on_state_cb;

	void RecordFatal(uint64_t& counter, const char* msg)
	{
		++counter;
		if (!allow_assert_recording)
		{
			std::fprintf(stderr, "FATAL WASAPI ORACLE ASSERT: %s\n", msg);
			++g_failures;
		}
	}

	int InitStream(DeviceId devid, StreamHandle* outStream)
	{
		std::lock_guard<std::mutex> lock(mutex);
		++init_calls;
		if (!outStream)
			return CubebLifecycleConstants::kErrorInvalidParameter;
		*outStream = nullptr;

		if (fail_init_invalid_format)
			return CubebLifecycleConstants::kErrorInvalidFormat;

		if (devid != nullptr)
		{
			if (devid != preferred_devid_token || !preferred_device_available)
				return CubebLifecycleConstants::kError;
		}
		else
		{
			if (!default_device_available)
				return CubebLifecycleConstants::kError;
		}

		auto stm = std::make_unique<FakeWasapiStream>();
		stm->id = next_id++;
		stm->devid = devid;
		stm->output_client = true;
		stm->thread_alive = false;
		stm->shutdown_event = false;
		stm->draining = false;
		stm->destroyed = false;
		stm->volume = 1.0f;
		stm->state_cb = on_state_cb;

		FakeWasapiStream* raw = stm.get();
		owned_streams.push_back(std::move(stm));
		*outStream = raw;
		++init_successes;
		return CubebLifecycleConstants::kOk;
	}

	int StartStream(StreamHandle stm)
	{
		std::function<void(FakeWasapiStream*, int)> cb;
		bool fireErrorFirst = false;
		{
			std::lock_guard<std::mutex> lock(mutex);
			++start_calls;
			if (!stm || stm->destroyed)
			{
				RecordFatal(uaf_or_null_hits, "StartStream called on null or destroyed stream");
				return CubebLifecycleConstants::kError;
			}
			// cubeb_wasapi.cpp:2945
			if (stm->thread_alive || stm->shutdown_event)
			{
				RecordFatal(fatal_xassert_2945_hits, "cubeb_wasapi.cpp:2945 XASSERT(stm && !stm->thread && !stm->shutdown_event)");
				return CubebLifecycleConstants::kError;
			}
			// cubeb_wasapi.cpp:2946
			if (!stm->output_client)
			{
				RecordFatal(fatal_xassert_2946_hits, "cubeb_wasapi.cpp:2946 XASSERT(stm->output_client || stm->input_client)");
				return CubebLifecycleConstants::kError;
			}
			// cubeb_wasapi.cpp:911
			if (stm->draining)
			{
				RecordFatal(fatal_xassert_draining_hits, "cubeb_wasapi.cpp:911 XASSERT(!stm->draining)");
				return CubebLifecycleConstants::kError;
			}

			if (fail_next_start_invalidated)
			{
				fail_next_start_invalidated = false;
				// Mirrors stream_start_one_side(): close_wasapi_stream() nulls output_client,
				// setup_wasapi_stream() fails, and NO state_cb(ERROR) is emitted!
				stm->output_client = false;
				return CubebLifecycleConstants::kError;
			}

			stm->thread_alive = true;
			stm->shutdown_event = true;
			cb = stm->state_cb;
			fireErrorFirst = inject_error_before_started_cb;
			if (fireErrorFirst)
			{
				inject_error_before_started_cb = false;
				stm->output_client = false;
			}
		}

		// Mirrors cubeb_wasapi.cpp:2970-2979 where render thread can emit ERROR
		// before wasapi_stream_start fires synchronous CUBEB_STATE_STARTED.
		if (cb && fireErrorFirst)
			cb(stm, CubebLifecycleConstants::kStateError);
		if (cb)
			cb(stm, CubebLifecycleConstants::kStateStarted);
		return CubebLifecycleConstants::kOk;
	}

	int StopStream(StreamHandle stm)
	{
		// Faithfully models stop_and_join_render_thread(): any in-flight render
		// thread callback completes before StopStream returns.
		std::lock_guard<std::mutex> renderJoinLock(render_thread_mutex);
		std::function<void(FakeWasapiStream*, int)> cb;
		{
			std::lock_guard<std::mutex> lock(mutex);
			++stop_calls;
			if (!stm || stm->destroyed)
			{
				RecordFatal(uaf_or_null_hits, "StopStream called on null or destroyed stream");
				return CubebLifecycleConstants::kError;
			}
			if (fail_next_stop_leave_thread)
			{
				fail_next_stop_leave_thread = false;
				// Mirrors output_client->Stop() returning AUDCLNT_E_DEVICE_INVALIDATED
				// before stop_and_join_render_thread() runs.
				return CubebLifecycleConstants::kError;
			}
			cb = stm->state_cb;
			stm->thread_alive = false;
			stm->shutdown_event = false;
		}
		if (cb)
			cb(stm, CubebLifecycleConstants::kStateStopped);
		return CubebLifecycleConstants::kOk;
	}

	void DestroyStream(StreamHandle stm)
	{
		std::lock_guard<std::mutex> renderJoinLock(render_thread_mutex);
		std::lock_guard<std::mutex> lock(mutex);
		++destroy_calls;
		if (!stm || stm->destroyed)
		{
			RecordFatal(uaf_or_null_hits, "DestroyStream called on null or already-destroyed stream");
			return;
		}
		// Mirrors wasapi_stream_destroy(): joins render thread unconditionally and closes stream.
		stm->thread_alive = false;
		stm->shutdown_event = false;
		stm->output_client = false;
		stm->destroyed = true;
	}

	int SetStreamVolume(StreamHandle stm, float volume)
	{
		std::lock_guard<std::mutex> lock(mutex);
		++volume_calls;
		if (!stm || stm->destroyed)
		{
			RecordFatal(uaf_or_null_hits, "SetStreamVolume called on null or destroyed stream");
			return CubebLifecycleConstants::kError;
		}
		if (!stm->output_client)
			return CubebLifecycleConstants::kError;
		stm->volume = volume;
		return CubebLifecycleConstants::kOk;
	}

	void OnLog(const char* message)
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (message)
			logs.emplace_back(message);
	}

	// Simulate WASAPI render loop reconfigure failure (exact #602/#603 sequence):
	// close_wasapi_stream() nulls output_client, setup_wasapi_stream() fails,
	// render thread exits (thread handle still unjoined), fires CUBEB_STATE_ERROR.
	void SimulateWasapiReconfigureError(FakeWasapiStream* stm)
	{
		std::lock_guard<std::mutex> renderLock(render_thread_mutex);
		std::function<void(FakeWasapiStream*, int)> cb;
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (!stm || stm->destroyed || !stm->thread_alive)
				return;
			stm->output_client = false;
			// Note: thread handle remains non-null until stop_and_join_render_thread!
			cb = stm->state_cb;
		}
		if (cb)
			cb(stm, CubebLifecycleConstants::kStateError);
	}

	void SimulateWasapiDrained(FakeWasapiStream* stm)
	{
		std::lock_guard<std::mutex> renderLock(render_thread_mutex);
		std::function<void(FakeWasapiStream*, int)> cb;
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (!stm || stm->destroyed || !stm->thread_alive)
				return;
			stm->draining = true;
			cb = stm->state_cb;
		}
		if (cb)
			cb(stm, CubebLifecycleConstants::kStateDrained);
	}

	void SimulateWasapiAsyncStopped(FakeWasapiStream* stm)
	{
		std::lock_guard<std::mutex> renderLock(render_thread_mutex);
		std::function<void(FakeWasapiStream*, int)> cb;
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (!stm || stm->destroyed || !stm->thread_alive)
				return;
			// Render thread stopped itself; thread handle still unjoined until stream_stop.
			cb = stm->state_cb;
		}
		if (cb)
			cb(stm, CubebLifecycleConstants::kStateStopped);
	}

	FakeWasapiStream* LatestLiveStream() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		for (auto it = owned_streams.rbegin(); it != owned_streams.rend(); ++it)
		{
			if (!(*it)->destroyed)
				return it->get();
		}
		return nullptr;
	}
};

struct BackendOpsRef
{
	using StreamHandle = FakeWasapiStream*;
	using DeviceId = const void*;

	FakeWasapiBackend* backend = nullptr;

	int InitStream(DeviceId devid, StreamHandle* outStream) { return backend->InitStream(devid, outStream); }
	int StartStream(StreamHandle stm) { return backend->StartStream(stm); }
	int StopStream(StreamHandle stm) { return backend->StopStream(stm); }
	void DestroyStream(StreamHandle stm) { backend->DestroyStream(stm); }
	int SetStreamVolume(StreamHandle stm, float vol) { return backend->SetStreamVolume(stm, vol); }
	void OnLog(const char* msg) { backend->OnLog(msg); }
};

using TestLifecycle = CubebStreamLifecycle<BackendOpsRef>;

std::string ReadRepoFile(const char* relPath)
{
	const std::filesystem::path p = std::filesystem::path(CEMU_REPO_ROOT_DIR) / relPath;
	std::ifstream ifs(p, std::ios::binary);
	if (!ifs.is_open())
		return {};
	return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

// 1. Proves the exact pre-fix CubebAPI::Play() bug triggers cubeb_wasapi.cpp:2946
//    and verifies CubebStreamLifecycle recovers cleanly with 0 XASSERT hits.
void TestBug602ReconfigureErrorRecovery()
{
	// Negative oracle: replay the exact pre-fix sequence (stop + start on same errored stream).
	{
		FakeWasapiBackend preFixOracle;
		preFixOracle.allow_assert_recording = true;
		FakeWasapiStream* stm = nullptr;
		CUBEB_CHECK(preFixOracle.InitStream(nullptr, &stm) == CubebLifecycleConstants::kOk);
		CUBEB_CHECK(preFixOracle.StartStream(stm) == CubebLifecycleConstants::kOk);
		preFixOracle.SimulateWasapiReconfigureError(stm);
		// Pre-fix CubebAPI::Play() called cubeb_stream_stop(m_stream) then cubeb_stream_start(m_stream):
		CUBEB_CHECK(preFixOracle.StopStream(stm) == CubebLifecycleConstants::kOk);
		CUBEB_CHECK(preFixOracle.StartStream(stm) != CubebLifecycleConstants::kOk);
		CUBEB_CHECK(preFixOracle.fatal_xassert_2946_hits == 1);
		preFixOracle.DestroyStream(stm);
		CUBEB_REACHED("pre_fix_602_oracle_reproduced");
	}

	// Fixed lifecycle: CUBEB_STATE_ERROR tears down dead stream, recreates fresh stream,
	// reapplies saved volume, clears stale ring, and resumes playback without fatal abort.
	{
		FakeWasapiBackend backend;
		TestLifecycle lc(BackendOpsRef{&backend}, nullptr);
		backend.on_state_cb = [&](FakeWasapiStream* s, int st) { lc.OnStateCallback(s, st); };

		int clears = 0;
		int trims = 0;
		auto clearFn = [&]() { ++clears; };
		auto trimFn = [&]() { ++trims; };

		CUBEB_CHECK(lc.InitInitial(1000) == TestLifecycle::InitOutcome::Ok);
		lc.SetVolume(0.42f);
		CUBEB_CHECK(lc.Play(1010, clearFn, trimFn));
		CUBEB_CHECK(lc.IsPlaying());
		CUBEB_CHECK(trims == 1);
		FakeWasapiStream* firstStream = backend.LatestLiveStream();
		CUBEB_CHECK(firstStream != nullptr);

		// Inject exact #602/#603 WASAPI reconfigure failure.
		backend.SimulateWasapiReconfigureError(firstStream);
		CUBEB_CHECK(lc.HasError());
		CUBEB_CHECK(!lc.IsPlaying());

		// Next Play() recreates stream immediately and preserves volume 0.42.
		CUBEB_CHECK(lc.Play(1013, clearFn, trimFn));
		CUBEB_CHECK(lc.IsPlaying());
		CUBEB_CHECK(!lc.HasError());
		CUBEB_CHECK(clears == 1);
		CUBEB_CHECK(firstStream->destroyed);
		CUBEB_CHECK(lc.GetRecreateCount() == 1);

		FakeWasapiStream* secondStream = backend.LatestLiveStream();
		CUBEB_CHECK(secondStream != nullptr && secondStream != firstStream);
		CUBEB_CHECK(std::fabs(secondStream->volume - 0.42f) < 1e-5f);

		lc.Shutdown();
		CUBEB_CHECK(backend.init_successes == backend.destroy_calls);
		CUBEB_CHECK(backend.fatal_xassert_2945_hits == 0);
		CUBEB_CHECK(backend.fatal_xassert_2946_hits == 0);
		CUBEB_CHECK(backend.fatal_xassert_draining_hits == 0);
		CUBEB_CHECK(backend.uaf_or_null_hits == 0);
		CUBEB_REACHED("fixed_602_recreate_recovery");
	}
	std::printf("[PASS] TestBug602ReconfigureErrorRecovery\n");
}

// 2. Prolonged device unplug (zero output devices) with capped backoff + automatic recovery.
void TestProlongedUnplugAndBackoffRecovery()
{
	FakeWasapiBackend backend;
	TestLifecycle lc(BackendOpsRef{&backend}, nullptr);
	backend.on_state_cb = [&](FakeWasapiStream* s, int st) { lc.OnStateCallback(s, st); };

	int clears = 0;
	int trims = 0;
	auto clearFn = [&]() { ++clears; };
	auto trimFn = [&]() { ++trims; };

	CUBEB_CHECK(lc.InitInitial(0) == TestLifecycle::InitOutcome::Ok);
	lc.SetVolume(0.65f);
	CUBEB_CHECK(lc.Play(10, clearFn, trimFn));

	// Unplug ONLY audio device on Windows.
	FakeWasapiStream* oldStm = backend.LatestLiveStream();
	backend.default_device_available = false;
	backend.SimulateWasapiReconfigureError(oldStm);

	// Immediate recovery at t=13ms tears down old stream, fails init once, schedules 250ms backoff.
	const uint64_t initBefore = backend.init_calls;
	CUBEB_CHECK(!lc.Play(13, clearFn, trimFn));
	CUBEB_CHECK(!lc.HasStream());
	CUBEB_CHECK(oldStm->destroyed);
	CUBEB_CHECK(backend.init_calls == initBefore + 1);

	// Simulate 3ms AX ticks for 240ms: MUST NOT spam InitStream on every tick!
	for (int64_t t = 16; t < 260; t += 3)
		CUBEB_CHECK(!lc.Play(t, clearFn, trimFn));
	CUBEB_CHECK(backend.init_calls == initBefore + 1);

	// Background mute while unplugged: SetVolume(0.0f) must be saved and never touch null stream.
	lc.SetVolume(0.0f);
	CUBEB_CHECK(backend.uaf_or_null_hits == 0);

	// At t=263ms (>= 13 + 250), second attempt fails -> 500ms backoff (next at 763ms).
	CUBEB_CHECK(!lc.Play(263, clearFn, trimFn));
	CUBEB_CHECK(backend.init_calls == initBefore + 2);
	CUBEB_CHECK(!lc.Play(700, clearFn, trimFn));
	CUBEB_CHECK(backend.init_calls == initBefore + 2);

	// User plugs headphones back in at t=800ms -> Play() recovers automatically with saved 0.0f volume!
	backend.default_device_available = true;
	CUBEB_CHECK(lc.Play(800, clearFn, trimFn));
	CUBEB_CHECK(lc.IsPlaying());
	CUBEB_CHECK(lc.HasStream());
	FakeWasapiStream* recovered = backend.LatestLiveStream();
	CUBEB_CHECK(recovered != nullptr);
	CUBEB_CHECK(std::fabs(recovered->volume - 0.0f) < 1e-5f);

	// Focus returns -> SetVolume(0.65f) applies cleanly.
	lc.SetVolume(0.65f);
	CUBEB_CHECK(std::fabs(recovered->volume - 0.65f) < 1e-5f);

	lc.Shutdown();
	CUBEB_CHECK(backend.init_successes == backend.destroy_calls);
	CUBEB_CHECK(backend.fatal_xassert_2945_hits == 0);
	CUBEB_CHECK(backend.fatal_xassert_2946_hits == 0);
	CUBEB_CHECK(backend.uaf_or_null_hits == 0);
	CUBEB_REACHED("prolonged_unplug_backoff_recovery");
	std::printf("[PASS] TestProlongedUnplugAndBackoffRecovery\n");
}

// 3. Error -> Stop() BEFORE Play() must destroy dead stream (never leave zombie stream).
void TestErrorThenStopThenPlay()
{
	FakeWasapiBackend backend;
	TestLifecycle lc(BackendOpsRef{&backend}, nullptr);
	backend.on_state_cb = [&](FakeWasapiStream* s, int st) { lc.OnStateCallback(s, st); };

	int clears = 0;
	int trims = 0;
	auto clearFn = [&]() { ++clears; };
	auto trimFn = [&]() { ++trims; };

	CUBEB_CHECK(lc.InitInitial(100) == TestLifecycle::InitOutcome::Ok);
	CUBEB_CHECK(lc.Play(110, clearFn, trimFn));
	FakeWasapiStream* s1 = backend.LatestLiveStream();

	backend.SimulateWasapiReconfigureError(s1);
	CUBEB_CHECK(lc.Stop(clearFn));
	CUBEB_CHECK(s1->destroyed);
	CUBEB_CHECK(!lc.HasStream());

	// Subsequent Play() must immediately create a fresh stream and start cleanly.
	CUBEB_CHECK(lc.Play(120, clearFn, trimFn));
	CUBEB_CHECK(lc.IsPlaying());
	FakeWasapiStream* s2 = backend.LatestLiveStream();
	CUBEB_CHECK(s2 != nullptr && s2 != s1);

	lc.Shutdown();
	CUBEB_CHECK(backend.init_successes == backend.destroy_calls);
	CUBEB_CHECK(backend.fatal_xassert_2945_hits == 0);
	CUBEB_CHECK(backend.fatal_xassert_2946_hits == 0);
	CUBEB_REACHED("error_then_stop_then_play");
	std::printf("[PASS] TestErrorThenStopThenPlay\n");
}

// 4. StartStream failure (AUDCLNT_E_DEVICE_INVALIDATED closing output_client without
//    CUBEB_STATE_ERROR) and StopStream failure (leaving render thread alive).
void TestStartFailureAndStopFailureTeardown()
{
	FakeWasapiBackend backend;
	TestLifecycle lc(BackendOpsRef{&backend}, nullptr);
	backend.on_state_cb = [&](FakeWasapiStream* s, int st) { lc.OnStateCallback(s, st); };

	int clears = 0;
	int trims = 0;
	auto clearFn = [&]() { ++clears; };
	auto trimFn = [&]() { ++trims; };

	CUBEB_CHECK(lc.InitInitial(0) == TestLifecycle::InitOutcome::Ok);
	FakeWasapiStream* s1 = backend.LatestLiveStream();

	// Failure Mode B: stream_start fails and nulls output_client without firing state_cb(ERROR).
	backend.fail_next_start_invalidated = true;
	CUBEB_CHECK(!lc.Play(10, clearFn, trimFn));
	CUBEB_CHECK(s1->destroyed);
	CUBEB_CHECK(!lc.HasStream());

	// After backoff, Play() creates a fresh stream and succeeds without hitting XASSERT 2946.
	CUBEB_CHECK(lc.Play(300, clearFn, trimFn));
	CUBEB_CHECK(lc.IsPlaying());
	FakeWasapiStream* s2 = backend.LatestLiveStream();
	CUBEB_CHECK(s2 != nullptr && s2 != s1);

	// Failure Mode C: stream_stop fails, leaving thread alive; Stop() must destroy s2.
	backend.fail_next_stop_leave_thread = true;
	CUBEB_CHECK(!lc.Stop(clearFn));
	CUBEB_CHECK(s2->destroyed);
	CUBEB_CHECK(!lc.HasStream());

	// Next Play() recreates immediately without hitting XASSERT 2945.
	CUBEB_CHECK(lc.Play(310, clearFn, trimFn));
	CUBEB_CHECK(lc.IsPlaying());

	lc.Shutdown();
	CUBEB_CHECK(backend.init_successes == backend.destroy_calls);
	CUBEB_CHECK(backend.fatal_xassert_2945_hits == 0);
	CUBEB_CHECK(backend.fatal_xassert_2946_hits == 0);
	CUBEB_REACHED("start_and_stop_failure_teardown");
	std::printf("[PASS] TestStartFailureAndStopFailureTeardown\n");
}

// 5. Async DRAINED, async STOPPED, and StartStream/ERROR race ordering.
void TestDrainedAsyncStoppedAndStartRace()
{
	FakeWasapiBackend backend;
	TestLifecycle lc(BackendOpsRef{&backend}, nullptr);
	backend.on_state_cb = [&](FakeWasapiStream* s, int st) { lc.OnStateCallback(s, st); };

	int clears = 0;
	int trims = 0;
	auto clearFn = [&]() { ++clears; };
	auto trimFn = [&]() { ++trims; };

	CUBEB_CHECK(lc.InitInitial(0) == TestLifecycle::InitOutcome::Ok);
	CUBEB_CHECK(lc.Play(10, clearFn, trimFn));
	FakeWasapiStream* s1 = backend.LatestLiveStream();

	// Async CUBEB_STATE_STOPPED while started -> Play() stops (joins thread) before restarting.
	backend.SimulateWasapiAsyncStopped(s1);
	CUBEB_CHECK(!lc.IsPlaying());
	CUBEB_CHECK(lc.Play(20, clearFn, trimFn));
	CUBEB_CHECK(lc.IsPlaying());
	CUBEB_CHECK(!s1->destroyed); // clean stop + restart on healthy stream

	// Async CUBEB_STATE_DRAINED -> WASAPI never clears stm->draining, so Play() must recreate!
	backend.SimulateWasapiDrained(s1);
	CUBEB_CHECK(lc.Play(30, clearFn, trimFn));
	CUBEB_CHECK(s1->destroyed);
	CUBEB_CHECK(lc.IsPlaying());
	FakeWasapiStream* s2 = backend.LatestLiveStream();
	CUBEB_CHECK(s2 != nullptr && s2 != s1);

	// Race: render thread fires CUBEB_STATE_ERROR BEFORE wasapi_stream_start fires CUBEB_STATE_STARTED.
	CUBEB_CHECK(lc.Stop(clearFn));
	backend.inject_error_before_started_cb = true;
	CUBEB_CHECK(!lc.Play(40, clearFn, trimFn));
	CUBEB_CHECK(!lc.IsPlaying());
	CUBEB_CHECK(s2->destroyed);

	// After backoff, Play() recovers cleanly.
	CUBEB_CHECK(lc.Play(400, clearFn, trimFn));
	CUBEB_CHECK(lc.IsPlaying());

	// Stale callback for previously destroyed stream MUST be ignored!
	FakeWasapiStream* s3 = backend.LatestLiveStream();
	lc.OnStateCallback(s1, CubebLifecycleConstants::kStateError);
	lc.OnStateCallback(s2, CubebLifecycleConstants::kStateStopped);
	CUBEB_CHECK(lc.IsPlaying());
	CUBEB_CHECK(!lc.HasError());
	CUBEB_CHECK(!s3->destroyed);

	lc.Shutdown();
	CUBEB_CHECK(backend.init_successes == backend.destroy_calls);
	CUBEB_CHECK(backend.fatal_xassert_2945_hits == 0);
	CUBEB_CHECK(backend.fatal_xassert_2946_hits == 0);
	CUBEB_CHECK(backend.fatal_xassert_draining_hits == 0);
	CUBEB_REACHED("drained_async_stopped_and_race");
	std::printf("[PASS] TestDrainedAsyncStoppedAndStartRace\n");
}

// 6. Zero output devices at startup, invalid format rejection, and preferred-device fallback.
void TestStartupZeroDeviceAndPreferredFallback()
{
	// 6a: Zero devices at boot -> DeferredNoDevice, recovers once a device appears.
	{
		FakeWasapiBackend backend;
		backend.default_device_available = false;
		TestLifecycle lc(BackendOpsRef{&backend}, nullptr);
		backend.on_state_cb = [&](FakeWasapiStream* s, int st) { lc.OnStateCallback(s, st); };

		int clears = 0;
		int trims = 0;
		auto clearFn = [&]() { ++clears; };
		auto trimFn = [&]() { ++trims; };

		CUBEB_CHECK(lc.InitInitial(0) == TestLifecycle::InitOutcome::DeferredNoDevice);
		CUBEB_CHECK(!lc.HasStream());
		lc.SetVolume(0.75f);
		CUBEB_CHECK(lc.Stop(clearFn));
		CUBEB_CHECK(!lc.Play(50, clearFn, trimFn));

		backend.default_device_available = true;
		CUBEB_CHECK(lc.Play(300, clearFn, trimFn));
		CUBEB_CHECK(lc.IsPlaying());
		FakeWasapiStream* s = backend.LatestLiveStream();
		CUBEB_CHECK(s != nullptr && std::fabs(s->volume - 0.75f) < 1e-5f);
		lc.Shutdown();
		CUBEB_CHECK(backend.init_successes == backend.destroy_calls);
		CUBEB_REACHED("startup_zero_device_deferred_recovery");
	}

	// 6b: Invalid format still reports FatalInvalidParam.
	{
		FakeWasapiBackend backend;
		backend.fail_init_invalid_format = true;
		TestLifecycle lc(BackendOpsRef{&backend}, nullptr);
		CUBEB_CHECK(lc.InitInitial(0) == TestLifecycle::InitOutcome::FatalInvalidParam);
		CUBEB_REACHED("startup_invalid_format_fatal");
	}

	// 6c: Preferred device unplugged mid-session -> falls back cleanly to default device (nullptr).
	{
		FakeWasapiBackend backend;
		TestLifecycle lc(BackendOpsRef{&backend}, backend.preferred_devid_token);
		backend.on_state_cb = [&](FakeWasapiStream* s, int st) { lc.OnStateCallback(s, st); };

		int clears = 0;
		int trims = 0;
		auto clearFn = [&]() { ++clears; };
		auto trimFn = [&]() { ++trims; };

		CUBEB_CHECK(lc.InitInitial(0) == TestLifecycle::InitOutcome::Ok);
		CUBEB_CHECK(lc.Play(10, clearFn, trimFn));
		FakeWasapiStream* s1 = backend.LatestLiveStream();
		CUBEB_CHECK(s1 != nullptr && s1->devid == backend.preferred_devid_token);

		// Preferred USB headset unplugged, system default speakers still available.
		backend.preferred_device_available = false;
		backend.SimulateWasapiReconfigureError(s1);

		CUBEB_CHECK(lc.Play(20, clearFn, trimFn));
		CUBEB_CHECK(lc.IsPlaying());
		FakeWasapiStream* s2 = backend.LatestLiveStream();
		CUBEB_CHECK(s2 != nullptr && s2->devid == nullptr);

		lc.Shutdown();
		CUBEB_CHECK(backend.init_successes == backend.destroy_calls);
		CUBEB_REACHED("preferred_device_fallback_to_default");
	}
	std::printf("[PASS] TestStartupZeroDeviceAndPreferredFallback\n");
}

// 7. Concurrent multithreaded stress: AX thread (Play/Stop) + GUI thread (SetVolume) +
//    WASAPI render thread (random ERROR/DRAINED/STOPPED + device unplug/replug waves).
void TestConcurrentStressZeroAbortsZeroLeaks()
{
	FakeWasapiBackend backend;
	TestLifecycle lc(BackendOpsRef{&backend}, nullptr);
	backend.on_state_cb = [&](FakeWasapiStream* s, int st) { lc.OnStateCallback(s, st); };

	CUBEB_CHECK(lc.InitInitial(0) == TestLifecycle::InitOutcome::Ok);

	std::atomic<bool> stop{false};
	std::atomic<int64_t> simClockMs{0};
	std::atomic<uint64_t> ringClears{0};
	std::atomic<uint64_t> ringTrims{0};
	std::atomic<uint64_t> wasapiTicks{0};
	std::mutex ringMutex; // verifies lock ordering: ringMutex never deadlocks with m_stream_mutex

	auto clearFn = [&]() {
		std::lock_guard<std::mutex> rl(ringMutex);
		ringClears.fetch_add(1, std::memory_order_relaxed);
	};
	auto trimFn = [&]() {
		std::lock_guard<std::mutex> rl(ringMutex);
		ringTrims.fetch_add(1, std::memory_order_relaxed);
	};

	std::thread axThread([&]() {
		std::mt19937 rng(0x6020603u);
		for (int i = 0; i < 4000 || (wasapiTicks.load(std::memory_order_acquire) < 64u && i < 200000); ++i)
		{
			const int64_t now = simClockMs.fetch_add(12, std::memory_order_relaxed);
			const uint32_t roll = rng() % 100u;
			if (roll < 85u)
				lc.Play(now, clearFn, trimFn);
			else
				lc.Stop(clearFn);
			if (i >= 4000 || (i & 63) == 63)
				std::this_thread::yield();
		}
		stop.store(true, std::memory_order_release);
	});

	std::thread guiThread([&]() {
		std::mt19937 rng(0xBEEF602u);
		while (!stop.load(std::memory_order_acquire))
		{
			const float vol = static_cast<float>(rng() % 101u) / 100.0f;
			lc.SetVolume(vol);
			std::this_thread::yield();
		}
	});

	std::thread wasapiThread([&]() {
		std::mt19937 rng(0xCAFE603u);
		while (!stop.load(std::memory_order_acquire))
		{
			wasapiTicks.fetch_add(1, std::memory_order_release);
			// Simulate data_cb briefly holding ringMutex concurrently.
			{
				std::lock_guard<std::mutex> rl(ringMutex);
			}
			FakeWasapiStream* stm = backend.LatestLiveStream();
			const uint32_t roll = rng() % 100u;
			if (roll < 15u)
			{
				std::lock_guard<std::mutex> bl(backend.mutex);
				backend.default_device_available = !backend.default_device_available;
			}
			else if (roll < 40u && stm)
			{
				backend.SimulateWasapiReconfigureError(stm);
			}
			else if (roll < 50u && stm)
			{
				backend.SimulateWasapiDrained(stm);
			}
			else if (roll < 60u && stm)
			{
				backend.SimulateWasapiAsyncStopped(stm);
			}
			else if (roll < 70u)
			{
				std::lock_guard<std::mutex> bl(backend.mutex);
				backend.fail_next_start_invalidated = true;
			}
			else if (roll < 78u)
			{
				std::lock_guard<std::mutex> bl(backend.mutex);
				backend.fail_next_stop_leave_thread = true;
			}
			std::this_thread::yield();
		}
	});

	axThread.join();
	guiThread.join();
	wasapiThread.join();

	// Restore device and verify clean final recovery + leak-free teardown.
	{
		std::lock_guard<std::mutex> bl(backend.mutex);
		backend.default_device_available = true;
		backend.fail_next_start_invalidated = false;
		backend.fail_next_stop_leave_thread = false;
	}
	const int64_t finalNow = simClockMs.load(std::memory_order_relaxed) + 2000;
	CUBEB_CHECK(lc.Play(finalNow, clearFn, trimFn));
	CUBEB_CHECK(lc.IsPlaying());

	lc.Shutdown();
	CUBEB_CHECK(!lc.HasStream());
	CUBEB_CHECK(backend.init_successes == backend.destroy_calls);
	CUBEB_CHECK(backend.fatal_xassert_2945_hits == 0);
	CUBEB_CHECK(backend.fatal_xassert_2946_hits == 0);
	CUBEB_CHECK(backend.fatal_xassert_draining_hits == 0);
	CUBEB_CHECK(backend.uaf_or_null_hits == 0);
	CUBEB_CHECK(lc.GetRecreateCount() > 0);
	CUBEB_REACHED("concurrent_stress_clean");
	std::printf("[PASS] TestConcurrentStressZeroAbortsZeroLeaks (recreates=%llu, inits=%llu, destroys=%llu)\n",
		static_cast<unsigned long long>(lc.GetRecreateCount()),
		static_cast<unsigned long long>(backend.init_successes),
		static_cast<unsigned long long>(backend.destroy_calls));
}

// 8. Verify real src/audio/CubebAPI.{h,cpp} delegates lifecycle to CubebStreamLifecycle,
//    guards Windows COM init on audio recovery threads, and never restarts errored streams in place.
void TestCubebApiSourceWiringInvariants()
{
	const std::string cubebH = ReadRepoFile("src/audio/CubebAPI.h");
	const std::string cubebCpp = ReadRepoFile("src/audio/CubebAPI.cpp");

	CUBEB_CHECK(!cubebH.empty());
	CUBEB_CHECK(!cubebCpp.empty());
	CUBEB_CHECK(cubebH.find("CubebStreamLifecycle.h") != std::string::npos);
	CUBEB_CHECK(cubebH.find("CubebStreamLifecycle<") != std::string::npos);
	CUBEB_CHECK(cubebCpp.find("ScopedComInit") != std::string::npos);
	CUBEB_CHECK(cubebCpp.find("m_lifecycle.Play(") != std::string::npos);
	CUBEB_CHECK(cubebCpp.find("m_lifecycle.Stop(") != std::string::npos);
	CUBEB_CHECK(cubebCpp.find("m_lifecycle.SetVolume(") != std::string::npos);
	CUBEB_CHECK(cubebCpp.find("m_lifecycle.OnStateCallback(") != std::string::npos);
	CUBEB_CHECK(cubebCpp.find("m_lifecycle.Shutdown()") != std::string::npos);
	CUBEB_CHECK(cubebCpp.find("s_context = nullptr;") != std::string::npos);
	// Old fatal pattern (stop without destroy followed by start on same m_stream) must be gone.
	CUBEB_CHECK(cubebCpp.find("will reset and restart on next Play()") == std::string::npos);
	CUBEB_CHECK(cubebCpp.find("cubeb_stream_set_volume(m_stream") == std::string::npos);
	CUBEB_REACHED("cubeb_api_wiring_verified");
	std::printf("[PASS] TestCubebApiSourceWiringInvariants\n");
}

} // namespace

int main()
{
	TestBug602ReconfigureErrorRecovery();
	TestProlongedUnplugAndBackoffRecovery();
	TestErrorThenStopThenPlay();
	TestStartFailureAndStopFailureTeardown();
	TestDrainedAsyncStoppedAndStartRace();
	TestStartupZeroDeviceAndPreferredFallback();
	TestConcurrentStressZeroAbortsZeroLeaks();
	TestCubebApiSourceWiringInvariants();

	static const char* const kRequiredReached[] = {
		"pre_fix_602_oracle_reproduced",
		"fixed_602_recreate_recovery",
		"prolonged_unplug_backoff_recovery",
		"error_then_stop_then_play",
		"start_and_stop_failure_teardown",
		"drained_async_stopped_and_race",
		"startup_zero_device_deferred_recovery",
		"startup_invalid_format_fatal",
		"preferred_device_fallback_to_default",
		"concurrent_stress_clean",
		"cubeb_api_wiring_verified",
	};
	for (const char* tag : kRequiredReached)
	{
		if (g_reached[tag] == 0)
		{
			std::fprintf(stderr, "FAIL: required reachability tag not hit: %s\n", tag);
			++g_failures;
		}
	}

	if (g_failures != 0)
	{
		std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("ALL CUBEB STREAM LIFECYCLE TESTS PASSED (%zu/11 reachability tags hit)\n", g_reached.size());
	return 0;
}
