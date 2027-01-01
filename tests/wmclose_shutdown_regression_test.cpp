// Red-before-fix / green-after-fix regression suite for mid-match WM_CLOSE
// shutdown crash (P0: VK_ERROR_DEVICE_LOST exit=3 from GUI-thread Disengage)
// and >20s shutdown hang (P1: RollbackHarness blocking ::recv() on Windows,
// uninterruptable RPC waits, stalled WinHTTP background GET / Chat outbox POST).
//
// Strictly headless and loopback-only: zero GUI windows, zero LAN/WAN packets.

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/ForGloryChatClient.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Rollback/RollbackHarnessServer.h"
#include "Cafe/Rollback/RollbackNet.h"

#include "wiiunet/transport.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "TestEnv.h"

namespace
{
	int g_failures = 0;
	std::mutex g_reachedMtx;
	std::map<std::string, uint64_t> g_reached;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] wmclose_shutdown_regression_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

	void MarkReached(const char* tag)
	{
		std::lock_guard lk(g_reachedMtx);
		g_reached[tag]++;
	}

	uint64_t ReachedCount(const char* tag)
	{
		std::lock_guard lk(g_reachedMtx);
		const auto it = g_reached.find(tag);
		return (it != g_reached.end()) ? it->second : 0ull;
	}

#define WMC_CHECK(expr) Check((expr), #expr, __LINE__)
#define REACHED(tag) MarkReached(tag)

	int64_t ElapsedMs(std::chrono::steady_clock::time_point t0)
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - t0).count();
	}

	std::string ReadWholeFile(const std::filesystem::path& p)
	{
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs)
			return {};
		std::ostringstream oss;
		oss << ifs.rdbuf();
		return oss.str();
	}

	std::string StripComments(const std::string& src)
	{
		std::string out;
		out.reserve(src.size());
		bool inLine = false;
		bool inBlock = false;
		bool inStr = false;
		bool esc = false;
		for (size_t i = 0; i < src.size(); ++i)
		{
			const char c = src[i];
			const char n = (i + 1 < src.size()) ? src[i + 1] : '\0';
			if (inLine)
			{
				if (c == '\n')
				{
					inLine = false;
					out.push_back(c);
				}
				continue;
			}
			if (inBlock)
			{
				if (c == '*' && n == '/')
				{
					inBlock = false;
					++i;
				}
				continue;
			}
			if (inStr)
			{
				out.push_back(c);
				if (esc)
					esc = false;
				else if (c == '\\')
					esc = true;
				else if (c == '"')
					inStr = false;
				continue;
			}
			if (c == '/' && n == '/')
			{
				inLine = true;
				++i;
				continue;
			}
			if (c == '/' && n == '*')
			{
				inBlock = true;
				++i;
				continue;
			}
			if (c == '"')
				inStr = true;
			out.push_back(c);
		}
		return out;
	}

	std::string SliceFunctionBody(const std::string& code, const std::string& signature)
	{
		const size_t pos = code.find(signature);
		if (pos == std::string::npos)
			return {};
		const size_t open = code.find('{', pos);
		if (open == std::string::npos)
			return {};
		int depth = 0;
		for (size_t i = open; i < code.size(); ++i)
		{
			if (code[i] == '{')
				++depth;
			else if (code[i] == '}')
			{
				--depth;
				if (depth == 0)
					return code.substr(open, i - open + 1);
			}
		}
		return {};
	}

	TestNet::Socket ConnectLoopbackTcp(uint16_t port)
	{
		TestNet::Socket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (s == TestNet::kInvalidSocket)
			return TestNet::kInvalidSocket;
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(port);
		::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
		if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
		{
			TestNet::CloseSocket(s);
			return TestNet::kInvalidSocket;
		}
		return s;
	}

	TestNet::Socket BindLoopbackListener(uint16_t& outPort)
	{
		outPort = 0;
		TestNet::Socket ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (ls == TestNet::kInvalidSocket)
			return TestNet::kInvalidSocket;
		int reuse = 1;
		::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(0);
		::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
		if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(ls, 8) != 0)
		{
			TestNet::CloseSocket(ls);
			return TestNet::kInvalidSocket;
		}
		sockaddr_in bound{};
		TestNet::SockLen blen = sizeof(bound);
		if (::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) != 0)
		{
			TestNet::CloseSocket(ls);
			return TestNet::kInvalidSocket;
		}
		outPort = ntohs(bound.sin_port);
		return ls;
	}

	// Test 1: P0 live transport RequestNetStop() + SendDisconnectBurstOnly() from a
	// second thread (simulating Win32 GUI WM_CLOSE) while a simulated OSSched[core=0]
	// thread actively runs StepSession + PaceAndSampleSubframe, WITHOUT closing sockets
	// or disengaging CoW/GPU before the game thread exits.
	void TestP0NonDestructiveShutdownBurstDuringLiveMatch()
	{
		Rollback::WiiuNetAdapter peerA;
		Rollback::WiiuNetAdapter peerB;

		Rollback::WiiuNetConfig cfgA{};
		cfgA.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
		cfgA.sessionId = 0x574D4301u;
		cfgA.localSlot = 0;
		cfgA.numPlayers = 2;
		cfgA.localDelay = 1;
		cfgA.maxRollback = 8;
		cfgA.gcMode = true;
		cfgA.enableEarlyInputs = false;
		cfgA.bindHost = "127.0.0.1";
		cfgA.disconnectTimeoutUs = 4'000'000ull;

		Rollback::WiiuNetConfig cfgB = cfgA;
		cfgB.localSlot = 1;

		std::string errA, errB;
		WMC_CHECK(peerA.OpenSocket(cfgA, errA));
		WMC_CHECK(peerB.OpenSocket(cfgB, errB));
		const uint16_t portA = peerA.BoundPort();
		const uint16_t portB = peerB.BoundPort();
		WMC_CHECK(portA != 0u && portB != 0u);

		WMC_CHECK(peerA.SetPeer(wiiunet::PeerEndpoint{ 1, "127.0.0.1", portB }, errA));
		WMC_CHECK(peerB.SetPeer(wiiunet::PeerEndpoint{ 0, "127.0.0.1", portA }, errB));

		bool okA = false, okB = false;
		std::thread tA([&] { okA = peerA.CompleteHandshake(errA, true); });
		std::thread tB([&] { okB = peerB.CompleteHandshake(errB, true); });
		tA.join();
		tB.join();
		WMC_CHECK(okA && okB);
		if (!okA || !okB)
			return;

		// Simulate OSSched[core=0] running StepSession + PaceAndSampleSubframe in a live match
		// (Peer B intentionally stops stepping so Peer A enters a real stall/pace loop).
		std::atomic<bool> gameThreadEntered{ false };
		std::atomic<bool> gameThreadExited{ false };
		std::thread gameThread([&] {
			std::vector<Rollback::WiiuNetAdvanceOp> ops;
			Rollback::PadInput neutral{};
			neutral.hasRawGC = true;
			neutral.rawGC = GameCube::PadStatus::Neutral();
			for (int iter = 0; iter < 120; ++iter)
			{
				gameThreadEntered.store(true, std::memory_order_release);
				if (peerA.IsStopRequested())
					break;
				const bool stepped = peerA.StepSession(
					neutral,
					Rollback::WiiuNetAdapter::NowUs(),
					[](int32_t) { return true; },
					ops,
					/*blockingWait=*/true);
				if (!stepped || peerA.IsStopRequested())
					break;
				peerA.PaceAndSampleSubframe(peerA.CurrentFrame(), [&](double) { return neutral; });
			}
			gameThreadExited.store(true, std::memory_order_release);
		});

		const auto waitStart = std::chrono::steady_clock::now();
		while (!gameThreadEntered.load(std::memory_order_acquire) && ElapsedMs(waitStart) < 1000)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		WMC_CHECK(gameThreadEntered.load(std::memory_order_acquire));

		// Win32 GUI thread WM_CLOSE -> PrepareShutdownBeforeTitleStop():
		// signal STRICTLY ATOMIC RequestStop() while gameThread is live (zero non-atomic
		// m_transport / m_cfg reads or socket close from GUI thread).
		const auto tClose = std::chrono::steady_clock::now();
		peerA.RequestStop();

		// Simulated OSSchedulerEnd() join must complete quickly with zero crash/race.
		gameThread.join();
		const int64_t joinMs = ElapsedMs(tClose);
		WMC_CHECK(gameThreadExited.load(std::memory_order_acquire));
		WMC_CHECK(joinMs < 500);
		if (joinMs < 500)
			REACHED("p0_game_thread_exited_cleanly");

		// Strictly AFTER gameThread joined (simulating Rollback::OnTitleStopped() after
		// OSSchedulerEnd() + Latte_Stop()), send the kDisconnect burst cleanly with zero
		// concurrent guest-thread access to m_transport / m_cfg.
		const size_t sent = peerA.SendDisconnectBurst(3u);
		WMC_CHECK(sent >= 3u);
		if (sent >= 3u)
			REACHED("p0_send_disconnect_burst_after_stop");

		// Peer B must observe kDisconnect promptly (not wait for 4s timeout!).
		bool peerBSawDisconnect = false;
		const auto tPoll = std::chrono::steady_clock::now();
		while (ElapsedMs(tPoll) < 500)
		{
			peerB.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
			if (peerB.IsDisconnected())
			{
				peerBSawDisconnect = true;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		WMC_CHECK(peerBSawDisconnect);
		if (peerBSawDisconnect)
			REACHED("p0_peer_received_kdisconnect");

		// Perform final socket teardown cleanly.
		const auto tShut = std::chrono::steady_clock::now();
		peerA.Shutdown(/*sendDisconnectBurst=*/false);
		peerB.Shutdown(/*sendDisconnectBurst=*/false);
		WMC_CHECK(ElapsedMs(tShut) < 500);
		REACHED("p0_post_join_transport_shutdown");
	}

	// Test 2: P0 + P1-A + P1-B static structural invariants ensuring:
	// - SendShutdownDisconnectBurst() never calls DisengageGameplayMatchRollback,
	//   Rollback_WaitGpuIdle, g_cow.Shutdown, DisconnectWiiuNetHandover, or
	//   NotifyMatchSessionEnded (which would clear g_rankedMatchId and drop G8.22
	//   window-close report-leave on pre-match / Stage Striking / inter-game WM_CLOSE).
	// - RequestNetStop() and PrepareShutdownBeforeTitleStop() stay strictly atomic
	//   (never calling SendDisconnectBurstOnly while OSSched[core=0] is live).
	// - CafeSystem::ShutdownTitle() calls Rollback::OnTitleStopped() strictly after
	//   OSSchedulerEnd() + Latte_Stop() and before DestroyMemorySpace(), and
	//   OnTitleStopped() sends SendDisconnectBurstOnly() before CancelPreMatchAsync()
	//   and g_cow.Shutdown() with zero Rollback_WaitGpuIdle calls.
	void TestP0StructuralShutdownOrderingInvariants()
	{
#if defined(CEMU_REPO_ROOT_DIR)
		const std::filesystem::path root(CEMU_REPO_ROOT_DIR);

		const std::string peerTransportCode = StripComments(ReadWholeFile(root / "src/Cafe/Online/Smash4/Smash4PeerTransport.cpp"));
		const std::string burstBody = SliceFunctionBody(peerTransportCode, "void SendShutdownDisconnectBurst()");
		WMC_CHECK(!burstBody.empty());
		WMC_CHECK(burstBody.find("DisengageGameplayMatchRollback") == std::string::npos);
		WMC_CHECK(burstBody.find("Rollback_WaitGpuIdle") == std::string::npos);
		WMC_CHECK(burstBody.find("g_cow.Shutdown") == std::string::npos);
		WMC_CHECK(burstBody.find("DisconnectWiiuNetHandover") == std::string::npos);
		WMC_CHECK(burstBody.find("NotifyMatchSessionEnded") == std::string::npos);
		WMC_CHECK(burstBody.find("Rollback::RequestNetStop()") != std::string::npos);

		const std::string rollbackCode = StripComments(ReadWholeFile(root / "src/Cafe/Rollback/Rollback.cpp"));
		const std::string reqNetStopBody = SliceFunctionBody(rollbackCode, "void RequestNetStop()");
		WMC_CHECK(!reqNetStopBody.empty());
		WMC_CHECK(reqNetStopBody.find("g_net.RequestStop()") != std::string::npos);
		WMC_CHECK(reqNetStopBody.find("SendDisconnectBurstOnly") == std::string::npos);

		const std::string prepBody = SliceFunctionBody(rollbackCode, "void PrepareShutdownBeforeTitleStop()");
		WMC_CHECK(!prepBody.empty());
		WMC_CHECK(prepBody.find("CancelBoundaryWaits()") != std::string::npos);
		WMC_CHECK(prepBody.find("RequestNetStop()") != std::string::npos);
		WMC_CHECK(prepBody.find("SendDisconnectBurstOnly") == std::string::npos);
		WMC_CHECK(prepBody.find("DisengageGameplayMatchRollback") == std::string::npos);
		WMC_CHECK(prepBody.find("Rollback_WaitGpuIdle") == std::string::npos);
		WMC_CHECK(prepBody.find("g_cow.Shutdown") == std::string::npos);

		const std::string stoppedBody = SliceFunctionBody(rollbackCode, "void OnTitleStopped()");
		WMC_CHECK(!stoppedBody.empty());
		const size_t posFlushStopped = stoppedBody.find("FlushActiveNetSummaryIfNeeded()");
		const size_t posBurst = stoppedBody.find("g_net.SendDisconnectBurstOnly()");
		const size_t posCancelAsync = stoppedBody.find("g_net.CancelPreMatchAsync()");
		const size_t posCowShut = stoppedBody.find("g_cow.Shutdown()");
		WMC_CHECK(posFlushStopped != std::string::npos);
		WMC_CHECK(posBurst != std::string::npos);
		WMC_CHECK(posCancelAsync != std::string::npos);
		WMC_CHECK(posCowShut != std::string::npos);
		WMC_CHECK(posFlushStopped < posBurst && posBurst < posCancelAsync && posCancelAsync < posCowShut);
		WMC_CHECK(stoppedBody.find("PPCTimer_syncFromVirtualCycles") != std::string::npos);
		WMC_CHECK(stoppedBody.find("Rollback_WaitGpuIdle") == std::string::npos);

		// Gate B Root Cause #1: ShutdownAll() (invoked directly by harness `quit` RPC and main.cpp)
		// MUST flush live rollback match summaries BEFORE OnlinePlugin::Shutdown() detaches the
		// active transport adapter (SetTransportAdapter(nullptr)).
		const std::string shutAllBody = SliceFunctionBody(rollbackCode, "void ShutdownAll()");
		WMC_CHECK(!shutAllBody.empty());
		const size_t posFlushShutAll = shutAllBody.find("FlushActiveNetSummaryIfNeeded()");
		const size_t posPluginShut = shutAllBody.find("OnlinePlugin::Shutdown()");
		const size_t posOnStoppedShut = shutAllBody.find("OnTitleStopped()");
		WMC_CHECK(posFlushShutAll != std::string::npos);
		WMC_CHECK(posPluginShut != std::string::npos);
		WMC_CHECK(posOnStoppedShut != std::string::npos);
		WMC_CHECK(posFlushShutAll < posPluginShut && posPluginShut < posOnStoppedShut);

		// Gate B Root Cause #2: padscore.cpp MUST expose connected virtual URCC KPAD channel 0
		// across WPADProbe, WPADGetInfoAsync, _KPADRead, and TickFunction when opt-in
		// FORGLORY_SELFTEST_PAD=mapped_kpad is active (parity with gc_port1 in GameCubeAdapter.cpp).
		const std::string padscoreCode = StripComments(ReadWholeFile(root / "src/Cafe/OS/libs/padscore/padscore.cpp"));
		const std::string probeBody = SliceFunctionBody(padscoreCode, "void padscoreExport_WPADProbe(");
		const std::string infoBody = SliceFunctionBody(padscoreCode, "void padscoreExport_WPADGetInfoAsync(");
		const std::string kpadReadBody = SliceFunctionBody(padscoreCode, "sint32 _KPADRead(");
		const std::string tickBody = SliceFunctionBody(padscoreCode, "void TickFunction(");
		WMC_CHECK(probeBody.find("ShouldExposeSelfTestMappedKpadChannel") != std::string::npos);
		WMC_CHECK(infoBody.find("ShouldExposeSelfTestMappedKpadChannel") != std::string::npos);
		WMC_CHECK(kpadReadBody.find("ShouldExposeSelfTestMappedKpadChannel") != std::string::npos);
		WMC_CHECK(tickBody.find("ShouldExposeSelfTestMappedKpadChannel") != std::string::npos);

		const std::string cafeCode = StripComments(ReadWholeFile(root / "src/Cafe/CafeSystem.cpp"));
		const std::string shutTitleBody = SliceFunctionBody(cafeCode, "void ShutdownTitle()");
		WMC_CHECK(!shutTitleBody.empty());
		const size_t posSchedEnd = shutTitleBody.find("OSSchedulerEnd()");
		const size_t posLatteStop = shutTitleBody.find("Latte_Stop()");
		const size_t posOnStopped = shutTitleBody.find("Rollback::OnTitleStopped()");
		const size_t posDestroyMem = shutTitleBody.find("DestroyMemorySpace()");
		WMC_CHECK(posSchedEnd != std::string::npos);
		WMC_CHECK(posLatteStop != std::string::npos);
		WMC_CHECK(posOnStopped != std::string::npos);
		WMC_CHECK(posDestroyMem != std::string::npos);
		WMC_CHECK(posSchedEnd < posOnStopped && posLatteStop < posOnStopped && posOnStopped < posDestroyMem);

		const std::string netHdr = StripComments(ReadWholeFile(root / "src/Cafe/Rollback/RollbackNet.h"));
		const size_t clsPos = netHdr.find("class RollbackNet");
		WMC_CHECK(clsPos != std::string::npos);
		const std::string netCls = (clsPos != std::string::npos) ? netHdr.substr(clsPos) : std::string{};
		const std::string reqStopBody = SliceFunctionBody(netCls, "void RequestStop() noexcept");
		WMC_CHECK(!reqStopBody.empty());
		WMC_CHECK(reqStopBody.find("m_stopRequested.store(true") != std::string::npos);

		// P1 #5: VulkanRenderer::Shutdown() runs on LatteThread before ~VulkanRenderer() and
		// MUST guard ShutdownDecoupledPresent(), SubmitCommandBuffer(), and WaitDeviceIdle()
		// inside try/catch blocks so VK_ERROR_DEVICE_LOST never calls std::terminate().
		const std::string vkCode = StripComments(ReadWholeFile(root / "src/Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.cpp"));
		const std::string vkShutBody = SliceFunctionBody(vkCode, "void VulkanRenderer::Shutdown()");
		WMC_CHECK(!vkShutBody.empty());
		const size_t posTry1 = vkShutBody.find("try");
		const size_t posDecoupled = vkShutBody.find("ShutdownDecoupledPresent()");
		const size_t posCatch1 = (posDecoupled != std::string::npos)
			? vkShutBody.find("catch", posDecoupled)
			: std::string::npos;
		const size_t posSubmit = vkShutBody.find("SubmitCommandBuffer()");
		const size_t posWaitIdle = (posSubmit != std::string::npos)
			? vkShutBody.find("WaitDeviceIdle()", posSubmit)
			: std::string::npos;
		const size_t posCatch2 = (posSubmit != std::string::npos)
			? vkShutBody.find("catch", posSubmit)
			: std::string::npos;
		const size_t posShaderShut = vkShutBody.find("RendererShaderVk::Shutdown()");
		const size_t posPipeStop = vkShutBody.find("PipelineCompiler::CompileThreadPool_Stop()");
		WMC_CHECK(posTry1 != std::string::npos);
		WMC_CHECK(posDecoupled != std::string::npos && posTry1 < posDecoupled);
		WMC_CHECK(posCatch1 != std::string::npos && posDecoupled < posCatch1);
		WMC_CHECK(posSubmit != std::string::npos && posTry1 < posSubmit);
		WMC_CHECK(posWaitIdle != std::string::npos && posSubmit < posWaitIdle);
		WMC_CHECK(posCatch2 != std::string::npos && posWaitIdle < posCatch2);
		WMC_CHECK(posShaderShut != std::string::npos && posCatch2 < posShaderShut);
		WMC_CHECK(posPipeStop != std::string::npos && posCatch2 < posPipeStop);
		if (posTry1 != std::string::npos && posDecoupled != std::string::npos &&
		    posCatch1 != std::string::npos && posSubmit != std::string::npos &&
		    posWaitIdle != std::string::npos && posCatch2 != std::string::npos &&
		    posTry1 < posDecoupled && posDecoupled < posCatch1 &&
		    posSubmit < posWaitIdle && posWaitIdle < posCatch2 && posCatch2 < posPipeStop)
		{
			REACHED("p1_vulkan_shutdown_submit_guarded");
		}
		REACHED("p0_structural_invariants_verified");
#endif
	}

	// Test 3: P1 exact WM_CLOSE repro - RollbackHarness::TcpLineServer::Shutdown() MUST
	// return in < 500ms on Windows even when a connected TCP client stays open and idle
	// (red-before-fix: deadlocked >20s because Win32 ::shutdown(SD_BOTH) does not unblock ::recv()).
	void TestP1HarnessShutdownWithOpenIdleClientSocket()
	{
		RollbackHarness::TcpLineServer server;
		const bool started = server.Start(
			0,
			[](const std::string& line, std::string& outReply) {
				if (line.find("ping") != std::string::npos)
					outReply = "{\"ok\":true,\"pong\":true}";
				else
					outReply = "{\"ok\":true}";
				return RollbackHarness::TcpLineServer::LineDisposition::Continue;
			});
		WMC_CHECK(started);
		const uint16_t port = server.BoundPort();
		WMC_CHECK(port != 0u);
		if (!started || port == 0u)
			return;

		TestNet::Socket client = ConnectLoopbackTcp(port);
		WMC_CHECK(client != TestNet::kInvalidSocket);
		if (client == TestNet::kInvalidSocket)
		{
			server.Shutdown();
			return;
		}

		// Perform one real ping/pong exchange so HandleClient() is actively parked waiting
		// for the next line on this open TCP connection.
		const char* req = "{\"cmd\":\"ping\"}\n";
		WMC_CHECK(::send(client, req, static_cast<int>(std::strlen(req)), 0) > 0);
		char replyBuf[256]{};
		const int got = ::recv(client, replyBuf, static_cast<int>(sizeof(replyBuf) - 1), 0);
		WMC_CHECK(got > 0);
		WMC_CHECK(std::string(replyBuf, static_cast<size_t>(std::max(got, 0))).find("pong") != std::string::npos);

		// Intentionally KEEP `client` open and idle while calling server.Shutdown()!
		const auto t0 = std::chrono::steady_clock::now();
		server.Shutdown();
		const int64_t ms = ElapsedMs(t0);
		WMC_CHECK(!server.IsRunning());
		WMC_CHECK(ms < 500);
		if (ms < 500)
			REACHED("p1_harness_idle_client_shutdown_fast");

		TestNet::CloseSocket(client);
	}

	// Test 4: P1 RollbackHarness::TcpLineServer::Shutdown() MUST cancel an in-flight
	// long-blocking RPC (like wait_frame 30s / screenshot 10s) and join in < 500ms.
	void TestP1HarnessShutdownCancelsBlockingRpc()
	{
		std::mutex waitMtx;
		std::condition_variable waitCv;
		bool rpcEntered = false;
		bool rpcCanceled = false;

		RollbackHarness::TcpLineServer server;
		const bool started = server.Start(
			0,
			[&](const std::string&, std::string& outReply) {
				std::unique_lock lk(waitMtx);
				rpcEntered = true;
				waitCv.notify_all();
				waitCv.wait_for(lk, std::chrono::seconds(30), [&] { return rpcCanceled; });
				outReply = "{\"ok\":false,\"error\":\"canceled\"}";
				return RollbackHarness::TcpLineServer::LineDisposition::Continue;
			},
			[&]() {
				{
					std::lock_guard lk(waitMtx);
					rpcCanceled = true;
				}
				waitCv.notify_all();
			});
		WMC_CHECK(started);
		const uint16_t port = server.BoundPort();
		WMC_CHECK(port != 0u);
		if (!started || port == 0u)
			return;

		TestNet::Socket client = ConnectLoopbackTcp(port);
		WMC_CHECK(client != TestNet::kInvalidSocket);
		if (client == TestNet::kInvalidSocket)
		{
			server.Shutdown();
			return;
		}
		const char* req = "{\"cmd\":\"wait_frame\",\"args\":{\"frame\":999999}}\n";
		WMC_CHECK(::send(client, req, static_cast<int>(std::strlen(req)), 0) > 0);

		{
			std::unique_lock lk(waitMtx);
			WMC_CHECK(waitCv.wait_for(lk, std::chrono::seconds(2), [&] { return rpcEntered; }));
		}

		const auto t0 = std::chrono::steady_clock::now();
		server.Shutdown();
		const int64_t ms = ElapsedMs(t0);
		WMC_CHECK(rpcCanceled);
		WMC_CHECK(ms < 500);
		if (rpcCanceled && ms < 500)
			REACHED("p1_harness_blocking_rpc_canceled");

		TestNet::CloseSocket(client);
	}

	// Test 5: P1 CoreBackend::Detail::StopHttpWorker() MUST abort an in-flight 15s
	// stalled background GET and join in < 500ms (red-before-fix: hung 15 seconds).
	void TestP1StopHttpWorkerAbortsStalledBackgroundGet()
	{
		uint16_t port = 0u;
		TestNet::Socket ls = BindLoopbackListener(port);
		WMC_CHECK(ls != TestNet::kInvalidSocket && port != 0u);
		if (ls == TestNet::kInvalidSocket)
			return;

		std::atomic<bool> accepted{ false };
		std::atomic<bool> stopBlackhole{ false };
		std::thread blackhole([&] {
			TestNet::Socket conn = TestNet::kInvalidSocket;
			while (!stopBlackhole.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{ 0, 25'000 };
				if (::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv) > 0)
				{
					conn = ::accept(ls, nullptr, nullptr);
					if (conn != TestNet::kInvalidSocket)
					{
						// Drain request headers and intentionally send ZERO bytes.
						char reqBuf[1024]{};
						(void)::recv(conn, reqBuf, sizeof(reqBuf), 0);
						accepted.store(true, std::memory_order_release);
						while (!stopBlackhole.load(std::memory_order_acquire))
							std::this_thread::sleep_for(std::chrono::milliseconds(10));
						TestNet::CloseSocket(conn);
					}
				}
			}
			TestNet::CloseSocket(ls);
		});

		ForGloryOnline::CoreBackend::Detail::EnqueueHttpRequestAsync(
			"GET",
			"http://127.0.0.1:" + std::to_string(port) + "/v1/stalled-background-get",
			"",
			{},
			[](smash4_online::HttpPostResponse) {},
			/*timeoutMs=*/15000u);

		const auto tWait = std::chrono::steady_clock::now();
		while (!accepted.load(std::memory_order_acquire) && ElapsedMs(tWait) < 3000)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		WMC_CHECK(accepted.load(std::memory_order_acquire));

		const auto t0 = std::chrono::steady_clock::now();
		ForGloryOnline::CoreBackend::Detail::StopHttpWorker();
		const int64_t ms = ElapsedMs(t0);
		WMC_CHECK(ms < 500);
		if (ms < 500)
			REACHED("p1_http_worker_stalled_get_aborted_fast");

		stopBlackhole.store(true, std::memory_order_release);
		blackhole.join();
	}

	// Test 6: P1 ForGloryOnline::ChatClient::Shutdown() MUST abort BOTH an open NDJSON
	// stream AND an in-flight stalled POST /v1/chat/send in < 500ms (red-before-fix:
	// PostChatCommandSync did not register its WinHTTP handles so m_outboxThread hung 5s+).
	void TestP1ChatClientShutdownAbortsStalledOutboxPost()
	{
		const std::filesystem::path tmpDir =
			std::filesystem::temp_directory_path() / "cemu_wmclose_chat_shutdown_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		const std::string uid = "11111111-2222-3333-4444-555555555555";
		const std::string playKey = "0123456789abcdef0123456789abcdef";

		ForGloryOnline::ChatClient chat;
		// Pre-initialize identity without transport to know our Ed25519 pubkey hex.
		chat.Configure(tmpDir, uid, playKey, "http://127.0.0.1:1", "0.3.22-cemu-poyo", /*startTransport=*/false);
		const std::string pubHex = chat.IdentityPublicKeyHex();
		WMC_CHECK(pubHex.size() == 64u);

		uint16_t port = 0u;
		TestNet::Socket ls = BindLoopbackListener(port);
		WMC_CHECK(ls != TestNet::kInvalidSocket && port != 0u);
		if (ls == TestNet::kInvalidSocket)
		{
			std::filesystem::remove_all(tmpDir, ec);
			return;
		}

		std::atomic<bool> sendAccepted{ false };
		std::atomic<bool> stopServer{ false };
		std::vector<TestNet::Socket> heldSockets;
		std::mutex heldMtx;

		const std::string readyNdjson =
			"{\"type\":\"chat-hello-ok\",\"connToken\":\"abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789\"}\n"
			"{\"type\":\"chat-group\",\"group\":\"room:WMCT\",\"kind\":\"room\",\"you\":\"" + uid +
			"\",\"members\":[{\"uid\":\"" + uid + "\",\"displayName\":\"P1\",\"connectCode\":\"P1#0001\",\"idKey\":\"" + pubHex + "\"}]}\n";

		std::thread fakeChatSrv([&] {
			while (!stopServer.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{ 0, 25'000 };
				if (::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv) <= 0)
					continue;
				TestNet::Socket c = ::accept(ls, nullptr, nullptr);
				if (c == TestNet::kInvalidSocket)
					continue;
				char reqBuf[4096]{};
				const int n = ::recv(c, reqBuf, sizeof(reqBuf) - 1, 0);
				const std::string req(reqBuf, static_cast<size_t>(std::max(n, 0)));
				if (req.find("/v1/chat/stream") != std::string::npos)
				{
					// Send HTTP 200 chunked + ready/group NDJSON, then keep stream open forever.
					char chunkHdr[64]{};
					std::snprintf(chunkHdr, sizeof(chunkHdr), "%zx\r\n", readyNdjson.size());
					const std::string httpResp =
						"HTTP/1.1 200 OK\r\n"
						"Content-Type: application/x-ndjson\r\n"
						"Transfer-Encoding: chunked\r\n\r\n" +
						std::string(chunkHdr) + readyNdjson + "\r\n";
					(void)::send(c, httpResp.data(), static_cast<int>(httpResp.size()), 0);
				}
				else if (req.find("/v1/chat/send") != std::string::npos)
				{
					// Hold /v1/chat/send open with ZERO response bytes to stall PostChatCommandSync.
					sendAccepted.store(true, std::memory_order_release);
				}
				std::lock_guard lk(heldMtx);
				heldSockets.push_back(c);
			}
			TestNet::CloseSocket(ls);
		});

		chat.Configure(tmpDir, uid, playKey, "http://127.0.0.1:" + std::to_string(port),
			"0.3.22-cemu-poyo", /*startTransport=*/true);

		const auto tWait = std::chrono::steady_clock::now();
		while (!sendAccepted.load(std::memory_order_acquire) && ElapsedMs(tWait) < 4000)
		{
			if (chat.HasActiveGroup())
				(void)chat.Send("wmclose-stall-probe");
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
		}
		WMC_CHECK(sendAccepted.load(std::memory_order_acquire));

		const auto t0 = std::chrono::steady_clock::now();
		chat.Shutdown();
		const int64_t ms = ElapsedMs(t0);
		WMC_CHECK(ms < 500);
		if (ms < 500)
			REACHED("p1_chat_client_stalled_outbox_and_stream_shutdown_fast");

		stopServer.store(true, std::memory_order_release);
		fakeChatSrv.join();
		{
			std::lock_guard lk(heldMtx);
			for (TestNet::Socket s : heldSockets)
				TestNet::CloseSocket(s);
			heldSockets.clear();
		}
		std::filesystem::remove_all(tmpDir, ec);
	}

	// Test 7: P1-A (G8.22) WM_CLOSE during Ranked Stage Striking / pre-match CharPick
	// (!Rollback::IsActive()) MUST preserve Detail::g_rankedMatchId through
	// StageSetupEnd() so CoreBackend::Shutdown() -> EnqueueRankedWindowCloseLeaveIfActiveLocked()
	// flushes POST /v1/ranked/report-leave with cause="window_close".
	void TestP1ARankedPreMatchWindowClosePreservesReportLeave()
	{
		const std::filesystem::path tmpDir =
			std::filesystem::temp_directory_path() / "cemu_wmclose_ranked_leave_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		// Write minimal user.json so CoreBackend has uid/playKey for report-leave.
		{
			std::ofstream ofs(tmpDir / "user.json", std::ios::binary);
			ofs << "{\"uid\":\"11111111-2222-3333-4444-555555555555\","
			       "\"playKey\":\"0123456789abcdef0123456789abcdef\","
			       "\"displayName\":\"Tester\",\"connectCode\":\"TEST#1234\"}";
		}

		uint16_t httpPort = 0u;
		TestNet::Socket ls = BindLoopbackListener(httpPort);
		WMC_CHECK(ls != TestNet::kInvalidSocket && httpPort != 0u);
		if (ls == TestNet::kInvalidSocket)
		{
			std::filesystem::remove_all(tmpDir, ec);
			return;
		}

		std::atomic<bool> stopSrv{ false };
		std::mutex capMtx;
		std::string capturedReportLeaveReq;

		std::thread httpSrv([&] {
			while (!stopSrv.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{ 0, 25'000 };
				if (::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv) <= 0)
					continue;
				TestNet::Socket c = ::accept(ls, nullptr, nullptr);
				if (c == TestNet::kInvalidSocket)
					continue;
				TestNet::SetRecvTimeoutMs(c, 200u);
				std::string req;
				char buf[2048]{};
				for (int i = 0; i < 8; ++i)
				{
					const int n = ::recv(c, buf, sizeof(buf), 0);
					if (n <= 0)
						break;
					req.append(buf, static_cast<size_t>(n));
					if (req.find("\r\n\r\n") != std::string::npos)
					{
						// Check if full Content-Length body has arrived.
						const size_t hdrEnd = req.find("\r\n\r\n");
						const size_t clPos = req.find("Content-Length:");
						if (clPos == std::string::npos || clPos > hdrEnd)
							break;
						const size_t wantLen = static_cast<size_t>(std::strtoull(req.c_str() + clPos + 15, nullptr, 10));
						if (req.size() >= hdrEnd + 4u + wantLen)
							break;
					}
				}
				if (req.find("/v1/ranked/report-leave") != std::string::npos)
				{
					std::lock_guard lk(capMtx);
					capturedReportLeaveReq = req;
				}
				const std::string body = "{\"ok\":true,\"status\":\"ABANDONED\"}";
				const std::string resp =
					"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
					std::to_string(body.size()) + "\r\n\r\n" + body;
				(void)::send(c, resp.data(), static_cast<int>(resp.size()), 0);
				TestNet::CloseSocket(c);
			}
			TestNet::CloseSocket(ls);
		});

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "1");
		const std::string baseUrl = "http://127.0.0.1:" + std::to_string(httpPort);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43122u, baseUrl);

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "wmclose-ranked-sss-001";
		ho.mode = BrawlOnlineCore::SearchMode::Ranked;
		ho.localSlot = 0;
		ForGloryOnline::CoreBackend::RankedOnSessionStart(ho);
		ForGloryOnline::CoreBackend::RankedOnStageSelect();

		// Simulate pre-match / Stage Striking WM_CLOSE: SendShutdownDisconnectBurst()
		// runs StageSetupEnd() (and MUST NOT call NotifyMatchSessionEnded()), preserving
		// g_rankedMatchId so CoreBackend::Shutdown() sends POST /v1/ranked/report-leave.
		ForGloryOnline::CoreBackend::StageSetupEnd();
		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			WMC_CHECK(ForGloryOnline::CoreBackend::Detail::g_rankedMatchId == "wmclose-ranked-sss-001");
			WMC_CHECK(!ForGloryOnline::CoreBackend::Detail::g_rankedAbortReported);
		}

		const auto tShut = std::chrono::steady_clock::now();
		ForGloryOnline::CoreBackend::Shutdown();
		const int64_t shutMs = ElapsedMs(tShut);
		WMC_CHECK(shutMs < 1000);

		stopSrv.store(true, std::memory_order_release);
		httpSrv.join();
		TestEnv::Set("FORGLORY_DISABLE_CHAT", "");
		std::filesystem::remove_all(tmpDir, ec);

		std::string reqCopy;
		{
			std::lock_guard lk(capMtx);
			reqCopy = capturedReportLeaveReq;
		}
		WMC_CHECK(reqCopy.find("POST /v1/ranked/report-leave") != std::string::npos);
		WMC_CHECK(reqCopy.find("\"matchId\":\"wmclose-ranked-sss-001\"") != std::string::npos);
		WMC_CHECK(reqCopy.find("\"cause\":\"window_close\"") != std::string::npos);
		WMC_CHECK(reqCopy.find("\"beforeStageSelect\":false") != std::string::npos);
		if (reqCopy.find("\"matchId\":\"wmclose-ranked-sss-001\"") != std::string::npos &&
		    reqCopy.find("\"cause\":\"window_close\"") != std::string::npos)
		{
			REACHED("p1a_ranked_window_close_report_leave_sent");
		}
	}

	// Test 8: P0 #2 - CoreBackend::Shutdown() MUST dispatch POST /v1/live/{id}/stop
	// BEFORE StopHttpWorker() with timeoutMs <= 2500u so it flushes cleanly on close,
	// MUST leave g_httpWorker non-joinable after Shutdown() (never respawning an unjoined
	// std::thread -> std::terminate() at exit), and ResetSpectateStateLocked() MUST
	// enqueue 0 HTTP requests!
	void TestP0SpectateShutdownFlushesStopAndNeverRespawnsHttpWorker()
	{
		uint16_t port = 0u;
		TestNet::Socket ls = BindLoopbackListener(port);
		WMC_CHECK(ls != TestNet::kInvalidSocket && port != 0u);
		if (ls == TestNet::kInvalidSocket)
			return;

		std::mutex capMtx;
		std::vector<std::string> capturedReqs;
		std::atomic<bool> sawOffer{ false };
		std::atomic<bool> stopServer{ false };
		std::thread server([&] {
			while (!stopServer.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{ 0, 20'000 };
				if (::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv) > 0)
				{
					TestNet::Socket conn = ::accept(ls, nullptr, nullptr);
					if (conn != TestNet::kInvalidSocket)
					{
						TestNet::SetRecvTimeoutMs(conn, 500);
						std::string req;
						char buf[2048]{};
						const int n = ::recv(conn, buf, sizeof(buf) - 1, 0);
						if (n > 0)
							req.assign(buf, static_cast<size_t>(n));
						const bool isOffer = (req.find("/v1/live/offer") != std::string::npos);
						{
							std::lock_guard lk(capMtx);
							capturedReqs.push_back(req);
						}
						if (isOffer)
							sawOffer.store(true, std::memory_order_release);
						const std::string body = isOffer
							? R"({"role":"primary","fromFrame":0,"rateBps":24576})"
							: R"({"ok":true})";
						const std::string resp =
							"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
							std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
						(void)::send(conn, resp.c_str(), static_cast<int>(resp.size()), 0);
						TestNet::CloseSocket(conn);
					}
				}
			}
			TestNet::CloseSocket(ls);
		});

		const std::filesystem::path tmpDir =
			std::filesystem::temp_directory_path() / "cemu_wmclose_spectate_stop_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);
		const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
		{
			std::ofstream f(tmpDir / "user.json", std::ios::binary | std::ios::trunc);
			f << R"({"uid":"u-spec-shut","playKey":"pk-spec-shut","connectCode":"SPEC#002","displayName":"SpecShut","accountsUrl":")"
			  << baseUrl << R"("})";
		}

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "1");
		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, baseUrl);

		// Start a listed Game 1, wait for /offer to settle, then end Game 1 (leaving
		// g_spectateOfferSent=true across Between - exact C5 multi-game shutdown repro!).
		ForGloryOnline::CoreBackend::SpectateMatchMeta sm{};
		sm.matchId = "m-502-aabbccdd11223344";
		sm.gameNumber = 1u;
		sm.localSlot = 0u;
		sm.listed = true;
		sm.mode = "ranked";
		ForGloryOnline::CoreBackend::SpectateBeginMatch(sm);

		const auto tWait = std::chrono::steady_clock::now();
		while (!sawOffer.load(std::memory_order_acquire) && ElapsedMs(tWait) < 3000)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		WMC_CHECK(sawOffer.load(std::memory_order_acquire));

		ForGloryOnline::CoreBackend::SpectateEndGame();
		std::this_thread::sleep_for(std::chrono::milliseconds(50));

		// CoreBackend::Shutdown() MUST flush POST /v1/live/s4_502_aabbccdd11223344/stop
		// BEFORE StopHttpWorker() with timeoutMs <= 2500u and MUST leave g_httpWorker non-joinable!
		ForGloryOnline::CoreBackend::Detail::ResetLastSpectateStopTimeoutMsForTest();
		ForGloryOnline::CoreBackend::Shutdown();
		const uint32_t stopTimeoutMs =
			ForGloryOnline::CoreBackend::Detail::GetLastSpectateStopTimeoutMsForTest();
		WMC_CHECK(stopTimeoutMs > 0u && stopTimeoutMs <= 2500u);
		const bool workerJoinableAfterShutdown =
			ForGloryOnline::CoreBackend::Detail::IsHttpWorkerJoinableForTest();
		WMC_CHECK(!workerJoinableAfterShutdown);
		if (workerJoinableAfterShutdown)
			ForGloryOnline::CoreBackend::Detail::StopHttpWorker();

		stopServer.store(true, std::memory_order_release);
		server.join();

		bool sawStop = false;
		{
			std::lock_guard lk(capMtx);
			for (const auto& r : capturedReqs)
			{
				if (r.find("POST /v1/live/s4_502_aabbccdd11223344/stop") != std::string::npos)
					sawStop = true;
			}
		}
		WMC_CHECK(sawStop);

		// Directly verify ResetSpectateStateLocked() enqueues 0 HTTP requests even when
		// a listed spectate session is active/offered.
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, baseUrl);
		std::atomic<int> httpCallsDuringReset{ 0 };
		std::atomic<bool> countingReset{ false };
		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(
			[&](const std::string&,
			    const std::string& url,
			    const std::string&,
			    const std::vector<std::pair<std::string, std::string>>&,
			    std::function<void(smash4_online::HttpPostResponse)> cb) {
				if (countingReset.load(std::memory_order_acquire))
					httpCallsDuringReset.fetch_add(1, std::memory_order_acq_rel);
				if (url.find("/v1/live/offer") != std::string::npos)
					cb({ true, 200, R"({"role":"primary","fromFrame":0,"rateBps":24576})", {} });
				else
					cb({ true, 200, R"({"ok":true})", {} });
			});
		ForGloryOnline::CoreBackend::SpectateBeginMatch(sm);
		ForGloryOnline::CoreBackend::Detail::StopHttpWorker();
		countingReset.store(true, std::memory_order_release);
		{
			std::lock_guard lk(ForGloryOnline::CoreBackend::Detail::g_mtx);
			ForGloryOnline::CoreBackend::Detail::ResetSpectateStateLocked();
		}
		countingReset.store(false, std::memory_order_release);
		WMC_CHECK(httpCallsDuringReset.load(std::memory_order_acquire) == 0);
		WMC_CHECK(!ForGloryOnline::CoreBackend::Detail::IsHttpWorkerJoinableForTest());

		ForGloryOnline::CoreBackend::SetSpectateHttpSinkForTest(nullptr);
		ForGloryOnline::CoreBackend::Shutdown();
		ForGloryOnline::CoreBackend::SetActive(false);
		TestEnv::Set("FORGLORY_DISABLE_CHAT", "");
		std::filesystem::remove_all(tmpDir, ec);

		if (sawStop && !workerJoinableAfterShutdown &&
		    httpCallsDuringReset.load(std::memory_order_acquire) == 0)
		{
			REACHED("p0_spectate_shutdown_stop_flushed_no_respawn");
		}
	}
} // namespace

int main()
{
#if defined(_WIN32)
	WSADATA wsa{};
	WMC_CHECK(::WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif

	TestP0NonDestructiveShutdownBurstDuringLiveMatch();
	TestP0StructuralShutdownOrderingInvariants();
	TestP1HarnessShutdownWithOpenIdleClientSocket();
	TestP1HarnessShutdownCancelsBlockingRpc();
	TestP1StopHttpWorkerAbortsStalledBackgroundGet();
	TestP1ChatClientShutdownAbortsStalledOutboxPost();
	TestP1ARankedPreMatchWindowClosePreservesReportLeave();
	TestP0SpectateShutdownFlushesStopAndNeverRespawnsHttpWorker();

	// Verify deep reachability counters so no branch silently skipped.
	WMC_CHECK(ReachedCount("p0_send_disconnect_burst_after_stop") >= 1u);
	WMC_CHECK(ReachedCount("p0_game_thread_exited_cleanly") >= 1u);
	WMC_CHECK(ReachedCount("p0_peer_received_kdisconnect") >= 1u);
	WMC_CHECK(ReachedCount("p0_post_join_transport_shutdown") >= 1u);
#if defined(CEMU_REPO_ROOT_DIR)
	WMC_CHECK(ReachedCount("p0_structural_invariants_verified") >= 1u);
	WMC_CHECK(ReachedCount("p1_vulkan_shutdown_submit_guarded") >= 1u);
#endif
	WMC_CHECK(ReachedCount("p1_harness_idle_client_shutdown_fast") >= 1u);
	WMC_CHECK(ReachedCount("p1_harness_blocking_rpc_canceled") >= 1u);
	WMC_CHECK(ReachedCount("p1_http_worker_stalled_get_aborted_fast") >= 1u);
	WMC_CHECK(ReachedCount("p1_chat_client_stalled_outbox_and_stream_shutdown_fast") >= 1u);
	WMC_CHECK(ReachedCount("p1a_ranked_window_close_report_leave_sent") >= 1u);
	WMC_CHECK(ReachedCount("p0_spectate_shutdown_stop_flushed_no_respawn") >= 1u);

#if defined(_WIN32)
	::WSACleanup();
#endif

	if (g_failures != 0)
	{
		std::fprintf(stderr, "[CemuWmCloseShutdownRegression] FAILED (%d check(s))\n", g_failures);
		return 1;
	}
	std::printf("[CemuWmCloseShutdownRegression] PASS (all P0 + P1 WM_CLOSE shutdown invariants verified)\n");
	return 0;
}
