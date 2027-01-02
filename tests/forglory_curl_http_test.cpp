// SPDX-License-Identifier: GPL-2.0-or-later
// Unified cross-platform CurlHttp transport (Windows, Linux, macOS) and ChatClient NDJSON stream
// tested against an in-process loopback HTTP server. Contacts no external host.

#include "Cafe/Online/ForGlory/CurlHttp.h"
#include "Cafe/Online/ForGlory/ForGloryChatClient.h"
#include "Cafe/Online/ForGlory/ForGloryChatCrypto.h"

#include "TestEnv.h"

#include <curl/curl.h>

#if defined(__linux__)
#include <netdb.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

static std::atomic<int> g_lookups{ 0 };

#if defined(__linux__)
// Stands in for libc's resolver inside this program: any name lookup hangs, then fails, as with a
// dead DNS server. Literal addresses and "localhost" are not looked up by curl.
extern "C" int getaddrinfo(const char*, const char*, const struct addrinfo*, struct addrinfo**)
{
	++g_lookups;
	std::this_thread::sleep_for(std::chrono::milliseconds(1500));
	return EAI_AGAIN;
}
#endif

#ifdef FORGLORY_TEST_WRAP_SLIST_FREE
// The linker sends CurlHttp's curl_slist_free_all calls here (--wrap), to look at the text just
// before it is freed.
static std::atomic<int> g_slistNodes{ 0 };
static std::atomic<int> g_slistNodesNotWiped{ 0 };

extern "C" void __real_curl_slist_free_all(struct curl_slist* list);
extern "C" void __wrap_curl_slist_free_all(struct curl_slist* list)
{
	for (const curl_slist* node = list; node; node = node->next)
	{
		++g_slistNodes;
		if (node->data[0] != '\0')
			++g_slistNodesNotWiped;
	}
	__real_curl_slist_free_all(list);
}
#endif

namespace
{
	namespace CC = ForGloryOnline::ChatCrypto;
	namespace CurlHttp = ForGloryOnline::CurlHttp;
	using Clock = std::chrono::steady_clock;

#define HTTP_CHECK(cond)                                                                         \
	do                                                                                           \
	{                                                                                            \
		if (!(cond))                                                                             \
		{                                                                                        \
			std::fprintf(stderr, "HTTP_CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			std::_Exit(1);                                                                       \
		}                                                                                        \
	} while (0)

	long long MsSince(Clock::time_point start)
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
	}

	bool WaitFor(const std::function<bool()>& cond, int timeoutMs)
	{
		const auto start = Clock::now();
		while (!cond())
		{
			if (MsSince(start) > timeoutMs)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return true;
	}

	struct ServerRequest
	{
		std::string head; // request line and headers as sent, each line ending in \r\n
		std::string body;
	};

	class LoopbackServer
	{
	public:
		using Handler = std::function<void(LoopbackServer&, TestNet::Socket sock, const ServerRequest&)>;

		explicit LoopbackServer(Handler handler) : m_handler(std::move(handler))
		{
			m_listen = ::socket(AF_INET, SOCK_STREAM, 0);
			HTTP_CHECK(m_listen != TestNet::kInvalidSocket);
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			HTTP_CHECK(::bind(m_listen, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
			HTTP_CHECK(::listen(m_listen, 8) == 0);
			TestNet::SockLen len = sizeof(addr);
			HTTP_CHECK(::getsockname(m_listen, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
			m_port = ntohs(addr.sin_port);
			m_thread = std::thread([this] { AcceptLoop(); });
		}

		~LoopbackServer()
		{
			m_stop = true;
			m_thread.join();
			for (auto& t : m_workers)
				t.join();
			TestNet::CloseSocket(m_listen);
		}

		std::string Url(std::string_view path = {}) const
		{
			return "http://127.0.0.1:" + std::to_string(m_port) + std::string(path);
		}
		int Connections() const { return m_connections; }
		ServerRequest Last()
		{
			std::lock_guard lk(m_mtx);
			return m_last;
		}
		static void Send(TestNet::Socket sock, std::string_view data)
		{
			(void)TestNet::SendAll(sock, data.data(), data.size());
		}
		static void SendChunk(TestNet::Socket sock, std::string_view data)
		{
			char len[32];
			std::snprintf(len, sizeof(len), "%zx\r\n", data.size());
			Send(sock, len + std::string(data) + "\r\n");
		}
		// Keeps the connection open and silent until the client closes it or the server stops.
		void Hold(TestNet::Socket sock) const
		{
			while (!m_stop)
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(sock, &rfds);
				timeval tv{ 0, 10000 };
#if defined(_WIN32)
				const int ready = ::select(0, &rfds, nullptr, nullptr, &tv);
#else
				const int ready = ::select(sock + 1, &rfds, nullptr, nullptr, &tv);
#endif
				char c = 0;
				if (ready > 0 && ::recv(sock, &c, 1, 0) <= 0)
					return;
			}
		}

	private:
		void AcceptLoop()
		{
			while (!m_stop)
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(m_listen, &rfds);
				timeval tv{ 0, 10000 };
#if defined(_WIN32)
				const int ready = ::select(0, &rfds, nullptr, nullptr, &tv);
#else
				const int ready = ::select(m_listen + 1, &rfds, nullptr, nullptr, &tv);
#endif
				if (ready <= 0)
					continue;
				const TestNet::Socket sock = ::accept(m_listen, nullptr, nullptr);
				if (sock == TestNet::kInvalidSocket)
					continue;
				TestNet::DisableSigPipeOnSocket(sock);
				++m_connections;
				m_workers.emplace_back([this, sock] {
					ServerRequest req;
					if (ReadRequest(sock, req))
					{
						{
							std::lock_guard lk(m_mtx);
							m_last = req;
						}
						m_handler(*this, sock, req);
					}
					TestNet::CloseSocket(sock);
				});
			}
		}

		static bool ReadRequest(TestNet::Socket sock, ServerRequest& out)
		{
			TestNet::SetRecvTimeoutMs(sock, 5000);
			std::string raw;
			size_t need = std::string::npos;
			char buf[4096];
			while (raw.size() < need)
			{
				const int n = static_cast<int>(::recv(sock, buf, sizeof(buf), 0));
				if (n <= 0)
					return false;
				raw.append(buf, static_cast<size_t>(n));
				const size_t end = raw.find("\r\n\r\n");
				if (end == std::string::npos)
					continue;
				out.head = raw.substr(0u, end + 2u);
				const size_t cl = out.head.find("\r\nContent-Length: ");
				need = end + 4u + (cl == std::string::npos ? 0u : std::strtoul(out.head.c_str() + cl + 18u, nullptr, 10));
				out.body = raw.substr(end + 4u);
			}
			return true;
		}

		Handler m_handler;
		TestNet::Socket m_listen = TestNet::kInvalidSocket;
		uint16_t m_port = 0;
		std::atomic<bool> m_stop{ false };
		std::atomic<int> m_connections{ 0 };
		std::mutex m_mtx;
		ServerRequest m_last;
		std::thread m_thread;
		std::vector<std::thread> m_workers; // only touched by m_thread, then by the destructor
	};

	CurlHttp::Response Perform(const CurlHttp::Request& req)
	{
		CurlHttp::Transfer transfer;
		return transfer.Perform(req);
	}

	bool Contains(std::string_view text, std::string_view part)
	{
		return text.find(part) != std::string_view::npos;
	}

	void TestGetAndPost()
	{
		LoopbackServer server([](LoopbackServer&, TestNet::Socket sock, const ServerRequest&) {
			LoopbackServer::Send(sock,
				"HTTP/1.1 103 Early Hints\r\nETag: \"interim\"\r\n\r\n"
				"HTTP/1.1 201 Created\r\neTaG:  \"v1\" \r\nContent-Length: 5\r\n\r\nhello");
		});
		const CurlHttp::HeaderList headers{
			{ "X-Key", "old" }, { "X-Two", "2" }, { "x-key", "new" }, { "X-Empty", "" },
		};
		CurlHttp::Request req{};
		req.method = "GET";
		req.url = server.Url("/a?b=c");
		req.userAgent = "4Glory/test";
		req.headers = &headers;
		auto resp = Perform(req);
		HTTP_CHECK(resp.status == 201 && resp.body == "hello" && resp.etag == "\"v1\"" && resp.error.empty());
		std::string head = server.Last().head;
		HTTP_CHECK(head.rfind("GET /a?b=c HTTP/1.1\r\n", 0) == 0);
		HTTP_CHECK(Contains(head, "\r\nx-key: new\r\n") && !Contains(head, "old"));
		HTTP_CHECK(Contains(head, "\r\nX-Two: 2\r\n") && Contains(head, "\r\nUser-Agent: 4Glory/test\r\n"));
		HTTP_CHECK(!Contains(head, "X-Empty") && !Contains(head, "Accept:"));

		req.method = "POST";
		req.body = std::string_view("{\"a\":1}TAIL", 7u);
		resp = Perform(req);
		HTTP_CHECK(resp.status == 201);
		HTTP_CHECK(server.Last().head.rfind("POST /a?b=c HTTP/1.1\r\n", 0) == 0);
		HTTP_CHECK(server.Last().body == "{\"a\":1}");
		HTTP_CHECK(!Contains(server.Last().head, "Content-Type"));

		req.body = {};
		HTTP_CHECK(Perform(req).status == 201);
		HTTP_CHECK(Contains(server.Last().head, "\r\nContent-Length: 0\r\n"));

		// Binary POST body with embedded NUL bytes (mirrors spectate/replay binary payloads).
		const std::string binaryPayload("S4SH\x00\x01\x02\x00\xff\x00END", 13u);
		req.body = binaryPayload;
		resp = Perform(req);
		HTTP_CHECK(resp.status == 201 && resp.error.empty());
		HTTP_CHECK(server.Last().body.size() == binaryPayload.size() && server.Last().body == binaryPayload);
	}

	void TestBodyCap()
	{
		constexpr size_t kCap = 262144u;
		std::atomic<size_t> size{ 0u };
		LoopbackServer server([&](LoopbackServer&, TestNet::Socket sock, const ServerRequest&) {
			std::string body(size, 'x');
			body.back() = 'E';
			LoopbackServer::Send(sock, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(size) + "\r\n\r\n" + body);
		});
		CurlHttp::Request req{};
		req.method = "GET";
		req.url = server.Url("/");
		size = kCap;
		auto resp = Perform(req);
		HTTP_CHECK(resp.status == 200 && resp.error.empty() && resp.body.size() == kCap && resp.body.back() == 'E');
		size = kCap * 3u;
		resp = Perform(req);
		HTTP_CHECK(resp.status == 200 && resp.error.empty() && resp.body == std::string(kCap, 'x'));
	}

	void TestRedirectNotFollowed()
	{
		LoopbackServer target([](LoopbackServer&, TestNet::Socket sock, const ServerRequest&) {
			LoopbackServer::Send(sock, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
		});
		for (const char* status : { "301", "302", "303", "307", "308" })
		{
			LoopbackServer server([&](LoopbackServer&, TestNet::Socket sock, const ServerRequest&) {
				LoopbackServer::Send(sock, std::string("HTTP/1.1 ") + status + " Moved\r\nLocation: " +
					target.Url("/stolen") + "\r\nContent-Length: 0\r\n\r\n");
			});
			for (const char* method : { "GET", "POST" })
			{
				CurlHttp::Request req{};
				req.method = method;
				req.url = server.Url("/");
				HTTP_CHECK(Perform(req).status == std::atoi(status));
			}
			HTTP_CHECK(server.Connections() == 2);
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		HTTP_CHECK(target.Connections() == 0);
	}

	void TestRefusals()
	{
		LoopbackServer server([](LoopbackServer&, TestNet::Socket sock, const ServerRequest&) {
			LoopbackServer::Send(sock, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
		});
		const CurlHttp::HeaderList headers{
			{ "X-Good", "1" }, { "X-Good", "1\r\nX-Evil: 1" }, { "X-Lf", "1\nX-Evil: 1" },
			{ "X-Evil: 1\r\nX-Name", "1" }, { "X-Colon: X-Evil", "1" }, { "", "1" },
		};
		CurlHttp::Request req{};
		req.url = server.Url("/");
		req.headers = &headers;
		HTTP_CHECK(Perform(req).status == 200);
		const std::string head = server.Last().head;
		HTTP_CHECK(Contains(head, "\r\nX-Good: 1\r\n"));
		HTTP_CHECK(!Contains(head, "X-Evil") && !Contains(head, "X-Lf") && !Contains(head, "X-Name"));

		const int before = server.Connections();
		const std::string hostPort = server.Url().substr(7u);
		const std::string port = hostPort.substr(hostPort.find(':'));
		for (const std::string& url : {
			std::string("ftp://") + hostPort + "/", std::string("file:///etc/hostname"),
			std::string("file://localhost/etc/hostname"),
			"http://127.0.0.2" + port + "/", "http://example.invalid" + port + "/",
			"http://user@" + hostPort + "/", "http://localhost" + port + "\r\nX: 1", std::string() })
		{
			req.url = url;
			const auto resp = Perform(req);
			HTTP_CHECK(resp.status == 0 && !resp.error.empty());
		}
		req.url = server.Url("/");
		req.method = "GET / HTTP/1.1\r\nX-Evil:";
		HTTP_CHECK(Perform(req).status == 0);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		HTTP_CHECK(server.Connections() == before && g_lookups == 0);
	}

	void TestTimeoutsAndAbort()
	{
		std::atomic<bool> partial{ false };
		LoopbackServer server([&](LoopbackServer& self, TestNet::Socket sock, const ServerRequest&) {
			if (partial)
				LoopbackServer::Send(sock, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhalf");
			self.Hold(sock);
		});
		std::string secret = "secret";
		bool wiped = false;
		CurlHttp::Request req{};
		req.url = server.Url("/");
		req.body = secret;
		req.onBodySent = [&] {
			secret.assign(secret.size(), '\0');
			wiped = true;
		};
		req.totalTimeoutMs = 500u;
		auto start = Clock::now();
		auto resp = Perform(req);
		long long ms = MsSince(start);
		HTTP_CHECK(resp.status == 0 && !resp.error.empty() && ms >= 450 && ms < 1000);
		HTTP_CHECK(wiped && server.Last().body == "secret");

		// A status that came back is kept when the body then stalls.
		partial = true;
		resp = Perform(req);
		HTTP_CHECK(resp.status == 200 && resp.body == "half" && !resp.error.empty());

		req.totalTimeoutMs = 0u;
		req.idleTimeoutMs = 300u;
		start = Clock::now();
		resp = Perform(req);
		ms = MsSince(start);
		HTTP_CHECK(resp.status == 200 && !resp.error.empty() && !resp.cancelled && ms >= 290 && ms < 800);

		req.idleTimeoutMs = 0u;
		std::atomic<bool> stopping{ false };
		req.shouldAbort = [&] { return stopping.load(); };
		std::thread stopper([&] {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			stopping = true;
		});
		start = Clock::now();
		resp = Perform(req);
		HTTP_CHECK(resp.cancelled && MsSince(start) < 400);
		stopper.join();

		CurlHttp::Transfer early;
		early.Cancel();
		HTTP_CHECK(early.Perform(req).cancelled);
	}

	// Returning false from onBody stops a streaming response cleanly without error (RoomWatch SSE over).
	void TestOnBodyCleanStop()
	{
		LoopbackServer server([](LoopbackServer& self, TestNet::Socket sock, const ServerRequest&) {
			LoopbackServer::Send(sock, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
			LoopbackServer::SendChunk(sock, "event: over\ndata: {}\n\n");
			self.Hold(sock);
		});
		std::string seen;
		CurlHttp::Request req{};
		req.method = "GET";
		req.url = server.Url("/v1/live/s/watch");
		req.onBody = [&](std::string_view chunk) -> bool {
			seen.append(chunk);
			return seen.find("event: over") == std::string::npos;
		};
		const auto resp = Perform(req);
		HTTP_CHECK(resp.status == 200 && resp.error.empty() && !resp.cancelled);
		HTTP_CHECK(Contains(seen, "event: over"));
	}

#if defined(__linux__)
	// Cancelling must not wait for a resolver thread that is stuck in getaddrinfo().
	void TestCancelDuringNameLookup()
	{
		CurlHttp::Request req{};
		req.url = "https://slow.invalid/";
		const int before = g_lookups;
		long long ms = 0;
		{
			auto transfer = std::make_unique<CurlHttp::Transfer>();
			Clock::time_point cancelAt;
			std::thread stopper([&] {
				HTTP_CHECK(WaitFor([&] { return g_lookups > before; }, 2000));
				cancelAt = Clock::now();
				transfer->Cancel();
			});
			const auto resp = transfer->Perform(req);
			stopper.join();
			transfer.reset();
			ms = MsSince(cancelAt);
			HTTP_CHECK(resp.cancelled && resp.status == 0);
		}
#if LIBCURL_VERSION_NUM >= 0x081400
		HTTP_CHECK(ms < 200);
		std::printf("       cancel during a name lookup took %lld ms\n", ms);
#else
		std::printf("       cancel during a name lookup took %lld ms (libcurl < 8.14.0, no CURLMOPT_QUICK_EXIT)\n", ms);
#endif
		std::this_thread::sleep_for(std::chrono::milliseconds(1700));
	}
#endif

	constexpr const char* kUid = "11111111-1111-4111-8111-111111111111";
	const std::string kToken(64u, 'a');

	struct ChatFixture
	{
		std::filesystem::path dir;
		ForGloryOnline::ChatClient client;
		std::mutex mtx;
		std::string logs;

		ChatFixture()
		{
			static std::atomic<uint64_t> s_id{ 0u };
			const uint64_t id = ++s_id;
			const auto nowTicks = static_cast<unsigned long long>(Clock::now().time_since_epoch().count());
			dir = std::filesystem::temp_directory_path() /
				("forglory_curl_http_" + std::to_string(nowTicks) + "_" + std::to_string(id));
			std::error_code ec;
			std::filesystem::remove_all(dir, ec);
			HTTP_CHECK(std::filesystem::create_directories(dir, ec));
			client.SetLogCallback([this](const std::string& line) {
				std::lock_guard lk(mtx);
				logs += line + "\n";
			});
		}
		~ChatFixture()
		{
			client.Shutdown();
			std::error_code ec;
			std::filesystem::remove_all(dir, ec);
		}
		void Start(const std::string& baseUrl)
		{
			client.Configure(dir, kUid, "pk_secret_play_key", baseUrl, "1.2.3-test\r\n evil", true);
		}
		std::string Logs()
		{
			std::lock_guard lk(mtx);
			return logs;
		}
	};

	void TestStreamDeliveryAndStop()
	{
		std::atomic<bool> ended{ false };
		LoopbackServer server([&](LoopbackServer& self, TestNet::Socket sock, const ServerRequest&) {
			LoopbackServer::Send(sock, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
			// One line over the limit is dropped whole; the next one, cut in two, still arrives.
			LoopbackServer::SendChunk(sock, std::string(9000u, 'x') + "\n");
			LoopbackServer::SendChunk(sock, "{\"type\":\"chat-hello-ok\",");
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			LoopbackServer::SendChunk(sock, "\"connToken\":\"" + kToken + "\"}\r\n");
			self.Hold(sock);
			ended = true;
		});
		ChatFixture chat;
		const auto start = Clock::now();
		chat.Start(server.Url());
		HTTP_CHECK(WaitFor([&] { return chat.client.GetConnTokenForTest() == kToken; }, 2000));
		HTTP_CHECK(!ended);
		std::printf("       first line arrived after %lld ms, response still open\n", MsSince(start));
		const ServerRequest hello = server.Last();
		HTTP_CHECK(hello.head.rfind("POST /v1/chat/stream HTTP/1.1\r\n", 0) == 0);
		HTTP_CHECK(Contains(hello.head, "\r\nAccept: application/x-ndjson\r\n"));
		HTTP_CHECK(Contains(hello.head, "\r\nContent-Type: application/json\r\n"));
		HTTP_CHECK(Contains(hello.head, "\r\nUser-Agent: 4Glory/1.2.3-testevil\r\n"));
		HTTP_CHECK(Contains(hello.body, "pk_secret_play_key"));

		// Idle long enough for the stream thread to be blocked in its poll.
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		const auto stopStart = Clock::now();
		chat.client.Shutdown();
		const long long ms = MsSince(stopStart);
		std::printf("       stopping an idle stream took %lld ms\n", ms);
		HTTP_CHECK(ms < 200);
		HTTP_CHECK(server.Connections() == 1);
	}

	void TestChatCommandPost()
	{
		ChatFixture chat;
		chat.client.ResetForTesting(chat.dir, kUid);
		const std::string myKey = chat.client.IdentityPublicKeyHex();
		const std::string peerKey = CC::ToHex(CC::Identity(CC::RandomKey32()).PublicKey());
		const auto member = [](const std::string& uid, const std::string& key) {
			return "{\"uid\":\"" + uid + "\",\"displayName\":\"P\",\"connectCode\":\"P#1\",\"idKey\":\"" + key +
				"\",\"kx\":null,\"kxSig\":null}";
		};
		const std::string group = std::string("{\"type\":\"chat-group\",\"group\":\"room-LOOP-1\",\"kind\":\"room\",\"you\":\"") +
			kUid + "\",\"members\":[" + member(kUid, myKey) + "," +
			member("22222222-2222-4222-8222-222222222222", peerKey) + "]}\n";

		std::mutex mtx;
		std::vector<ServerRequest> sends;
		LoopbackServer server([&](LoopbackServer& self, TestNet::Socket sock, const ServerRequest& req) {
			if (Contains(req.head, "/v1/chat/stream"))
			{
				LoopbackServer::Send(sock, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
				LoopbackServer::SendChunk(sock, "{\"type\":\"chat-hello-ok\",\"connToken\":\"" + kToken + "\"}\n" + group);
				self.Hold(sock);
				return;
			}
			size_t n = 0;
			{
				std::lock_guard lk(mtx);
				sends.push_back(req);
				n = sends.size();
			}
			// The first is refused; the second succeeds with a body that never comes.
			LoopbackServer::Send(sock, n == 1u ? "HTTP/1.1 500 Oops\r\nContent-Length: 0\r\n\r\n"
											  : "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n");
			self.Hold(sock);
		});
		chat.Start(server.Url());
		HTTP_CHECK(WaitFor([&] {
			std::lock_guard lk(mtx);
			return sends.size() >= 2u;
		}, 4000));
		const auto stopStart = Clock::now();
		chat.client.Shutdown();
		HTTP_CHECK(MsSince(stopStart) < 200);
		HTTP_CHECK(Contains(chat.Logs(), "POST /v1/chat/send failed (http=500, curlErr=0)"));
		std::lock_guard lk(mtx);
		HTTP_CHECK(sends[0].body == sends[1].body && Contains(sends[0].body, "\"type\":\"chat-key\""));
		for (const auto& req : sends)
		{
			HTTP_CHECK(req.head.rfind("POST /v1/chat/send HTTP/1.1\r\n", 0) == 0);
			HTTP_CHECK(Contains(req.head, "\r\nX-Chat-Conn-Token: " + kToken + "\r\n"));
			HTTP_CHECK(Contains(req.head, "\r\nAccept: application/json\r\n"));
		}
	}

	void TestStreamRetries()
	{
		LoopbackServer server([](LoopbackServer&, TestNet::Socket sock, const ServerRequest&) {
			LoopbackServer::Send(sock, "HTTP/1.1 503 Busy\r\nContent-Length: 0\r\n\r\n");
		});
		ChatFixture chat;
		chat.Start(server.Url());
		HTTP_CHECK(WaitFor([&] { return server.Connections() >= 2; }, 3000));
		HTTP_CHECK(Contains(chat.Logs(), "stream connect failed (http=503"));
		const auto start = Clock::now();
		chat.client.Shutdown(); // now in the 2 s back-off
		HTTP_CHECK(MsSince(start) < 200);
	}

	void TestAuthDeniedStopsRetrying()
	{
		for (const char* status : { "401", "403" })
		{
			LoopbackServer server([&](LoopbackServer&, TestNet::Socket sock, const ServerRequest&) {
				LoopbackServer::Send(sock, std::string("HTTP/1.1 ") + status + " No\r\nContent-Length: 0\r\n\r\n");
			});
			ChatFixture chat;
			chat.Start(server.Url());
			HTTP_CHECK(WaitFor([&] { return Contains(chat.Logs(), "authDenied=1"); }, 2000));
			std::this_thread::sleep_for(std::chrono::milliseconds(1300)); // past the 1 s back-off
			HTTP_CHECK(server.Connections() == 1);
		}
	}

	void Run(const char* name, void (*test)())
	{
		test();
		std::printf("[PASS] %s\n", name);
		std::fflush(stdout);
	}
} // namespace

int main()
{
	TestNet::ScopedInit netInit;
	HTTP_CHECK(netInit.ok);

	// Loopback requests must not go to a proxy; nothing listens on this one.
	for (const char* name : { "http_proxy", "https_proxy", "all_proxy", "ALL_PROXY", "HTTPS_PROXY" })
		TestEnv::Set(name, "");
	TestEnv::Set("http_proxy", "http://127.0.0.1:1");
	TestEnv::Set("no_proxy", "");
	TestEnv::Set("NO_PROXY", "");

	Run("TestGetAndPost", TestGetAndPost);
	Run("TestBodyCap", TestBodyCap);
	Run("TestRedirectNotFollowed", TestRedirectNotFollowed);
	Run("TestRefusals", TestRefusals);
	Run("TestTimeoutsAndAbort", TestTimeoutsAndAbort);
	Run("TestOnBodyCleanStop", TestOnBodyCleanStop);
#if defined(__linux__)
	Run("TestCancelDuringNameLookup", TestCancelDuringNameLookup);
#endif
	Run("TestStreamDeliveryAndStop", TestStreamDeliveryAndStop);
	Run("TestChatCommandPost", TestChatCommandPost);
	Run("TestStreamRetries", TestStreamRetries);
	Run("TestAuthDeniedStopsRetrying", TestAuthDeniedStopsRetrying);
#ifdef FORGLORY_TEST_WRAP_SLIST_FREE
	HTTP_CHECK(g_slistNodes > 0 && g_slistNodesNotWiped == 0);
	std::printf("[PASS] header lists wiped before free (%d headers)\n", g_slistNodes.load());
#endif
	std::printf("ALL ForGloryCurlHttp TESTS PASSED\n");
	return 0;
}
