#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace RollbackHarness
{
	// Line-delimited JSON-over-TCP server shared by RollbackHarness and regression tests.
	// Uses bounded select() polling + SO_RCVTIMEO/SO_SNDTIMEO on client sockets so
	// Shutdown() ALWAYS joins its worker thread in < 100ms on Windows and POSIX even
	// when a connected TCP client stays open and idle (on Windows Winsock2,
	// ::shutdown(SD_BOTH) does NOT unblock a concurrent blocking ::recv() call).
	class TcpLineServer
	{
	public:
		enum class LineDisposition : uint8_t
		{
			Continue = 0,
			CloseClient = 1,
			QuitAfterReply = 2,
		};

		using LineHandler = std::function<LineDisposition(const std::string& line, std::string& outReplyLine)>;
		using CancelHandler = std::function<void()>;
		using QuitAfterReplyHandler = std::function<void()>;
		using LogHandler = std::function<void(const std::string&)>;

		TcpLineServer() = default;
		~TcpLineServer()
		{
			Shutdown();
		}

		TcpLineServer(const TcpLineServer&) = delete;
		TcpLineServer& operator=(const TcpLineServer&) = delete;

		bool Start(uint16_t port,
		           LineHandler onLine,
		           CancelHandler onCancel = nullptr,
		           QuitAfterReplyHandler onQuitAfterReply = nullptr,
		           LogHandler onLog = nullptr)
		{
			std::lock_guard lk(m_lifecycleMtx);
			if (m_running.load(std::memory_order_acquire))
				return true;

#if defined(_WIN32)
			WSADATA wsa{};
			if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
			{
				if (onLog)
					onLog("[RollbackHarness] WSAStartup() failed");
				return false;
			}
			m_wsaStarted = true;
#endif
			SocketHandle ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (ls == kInvalidSock)
			{
				if (onLog)
					onLog("[RollbackHarness] socket() failed");
				CleanupWsaLocked();
				return false;
			}
			int reuse = 1;
			::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_port = htons(port);
			::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
			if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == kSockError ||
			    ::listen(ls, 4) == kSockError)
			{
				if (onLog)
					onLog("[RollbackHarness] bind/listen failed on 127.0.0.1:" + std::to_string(port));
				CloseSock(ls);
				CleanupWsaLocked();
				return false;
			}

			uint16_t boundPort = port;
			sockaddr_in bound{};
			SockLen blen = sizeof(bound);
			if (::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) == 0)
				boundPort = ntohs(bound.sin_port);

			m_onLine = std::move(onLine);
			m_onCancel = std::move(onCancel);
			m_onQuitAfterReply = std::move(onQuitAfterReply);
			m_onLog = std::move(onLog);
			m_boundPort.store(boundPort, std::memory_order_release);
			m_running.store(true, std::memory_order_release);
			m_serverThread = std::thread(&TcpLineServer::ServerThreadMain, this, ls);
			return true;
		}

		void Shutdown()
		{
			std::lock_guard lk(m_lifecycleMtx);
			if (!m_running.exchange(false, std::memory_order_acq_rel))
				return;

			if (m_onCancel)
				m_onCancel();

			// Hint any connected client that we are closing; HandleClient polls select()
			// every 50ms and exits cleanly even if the peer never closes its end.
			const intptr_t cs = m_clientSock.load(std::memory_order_acquire);
			if (cs != -1)
			{
#if defined(_WIN32)
				::shutdown(static_cast<SocketHandle>(cs), SD_BOTH);
#else
				::shutdown(static_cast<SocketHandle>(cs), SHUT_RDWR);
#endif
			}

			bool detachedSelf = false;
			if (m_serverThread.joinable())
			{
				if (m_serverThread.get_id() == std::this_thread::get_id())
				{
					m_serverThread.detach();
					detachedSelf = true;
				}
				else
				{
					m_serverThread.join();
				}
			}

			m_boundPort.store(0u, std::memory_order_release);
			if (!detachedSelf)
				CleanupWsaLocked();
		}

		bool IsRunning() const noexcept
		{
			return m_running.load(std::memory_order_acquire);
		}

		uint16_t BoundPort() const noexcept
		{
			return m_boundPort.load(std::memory_order_acquire);
		}

	private:
#if defined(_WIN32)
		using SocketHandle = SOCKET;
		using SockLen = int;
		static constexpr SocketHandle kInvalidSock = INVALID_SOCKET;
		static constexpr int kSockError = SOCKET_ERROR;
		static constexpr int kSendFlags = 0;
		static void CloseSock(SocketHandle s) noexcept { ::closesocket(s); }
		static bool IsTimeoutErr() noexcept
		{
			const int e = ::WSAGetLastError();
			return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK;
		}
#else
		using SocketHandle = int;
		using SockLen = socklen_t;
		static constexpr SocketHandle kInvalidSock = -1;
		static constexpr int kSockError = -1;
#if defined(MSG_NOSIGNAL)
		static constexpr int kSendFlags = MSG_NOSIGNAL;
#else
		static constexpr int kSendFlags = 0;
#endif
		static void CloseSock(SocketHandle s) noexcept { ::close(s); }
		static bool IsTimeoutErr() noexcept
		{
			return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
		}
#endif

		void CleanupWsaLocked() noexcept
		{
#if defined(_WIN32)
			if (m_wsaStarted)
			{
				::WSACleanup();
				m_wsaStarted = false;
			}
#endif
		}

		static void ConfigureClientSocket(SocketHandle client) noexcept
		{
			int one = 1;
			::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
#if defined(_WIN32)
			const DWORD timeoutMs = 100u;
			::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
			::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
			timeval tv{};
			tv.tv_sec = 0;
			tv.tv_usec = 100'000;
			::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
			::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#endif
		}

		bool SendAll(SocketHandle sock, std::string_view data) const noexcept
		{
			while (!data.empty())
			{
				if (!m_running.load(std::memory_order_acquire))
					return false;
				const int sent = static_cast<int>(::send(sock, data.data(), static_cast<int>(data.size()), kSendFlags));
				if (sent > 0)
				{
					data.remove_prefix(static_cast<size_t>(sent));
					continue;
				}
				if (sent < 0 && IsTimeoutErr())
					continue;
				return false;
			}
			return true;
		}

		static int WaitReadableMs(SocketHandle sock, int timeoutMs) noexcept
		{
#if defined(_WIN32)
			fd_set rfds;
			FD_ZERO(&rfds);
			FD_SET(sock, &rfds);
			timeval tv{};
			tv.tv_sec = timeoutMs / 1000;
			tv.tv_usec = (timeoutMs % 1000) * 1000;
			return ::select(static_cast<int>(sock) + 1, &rfds, nullptr, nullptr, &tv);
#else
			pollfd pfd{};
			pfd.fd = sock;
			pfd.events = POLLIN;
			return ::poll(&pfd, 1, timeoutMs);
#endif
		}

		void HandleClient(SocketHandle client)
		{
			if (!m_running.load(std::memory_order_acquire))
			{
				CloseSock(client);
				return;
			}
			ConfigureClientSocket(client);
			m_clientSock.store(static_cast<intptr_t>(client), std::memory_order_release);

			std::string buffer;
			char tmp[4096];

			while (m_running.load(std::memory_order_acquire))
			{
				const int ready = WaitReadableMs(client, 50);
				if (ready == 0)
					continue;
				if (ready < 0)
				{
					if (IsTimeoutErr())
						continue;
					break;
				}
				if (!m_running.load(std::memory_order_acquire))
					break;

				const int n = static_cast<int>(::recv(client, tmp, sizeof(tmp), 0));
				if (n == 0)
					break;
				if (n < 0)
				{
					if (IsTimeoutErr())
						continue;
					break;
				}

				buffer.append(tmp, static_cast<size_t>(n));
				size_t nl = 0;
				bool clientDone = false;
				while ((nl = buffer.find('\n')) != std::string::npos)
				{
					std::string line = buffer.substr(0, nl);
					buffer.erase(0, nl + 1);
					if (!line.empty() && line.back() == '\r')
						line.pop_back();
					if (line.empty())
						continue;

					std::string outLine;
					const LineDisposition disp = m_onLine
						? m_onLine(line, outLine)
						: LineDisposition::CloseClient;

					if (!outLine.empty())
					{
						if (outLine.back() != '\n')
							outLine.push_back('\n');
						if (!SendAll(client, outLine))
						{
							clientDone = true;
							break;
						}
					}

					if (disp == LineDisposition::QuitAfterReply)
					{
						m_clientSock.store(-1, std::memory_order_release);
						CloseSock(client);
						if (m_onQuitAfterReply)
							m_onQuitAfterReply();
						return;
					}
					if (disp == LineDisposition::CloseClient || !m_running.load(std::memory_order_acquire))
					{
						clientDone = true;
						break;
					}
				}
				if (clientDone)
					break;
			}

			m_clientSock.store(-1, std::memory_order_release);
			CloseSock(client);
		}

		void ServerThreadMain(SocketHandle ls)
		{
			if (m_onLog)
			{
				m_onLog("[RollbackHarness] Listening on 127.0.0.1:" +
					std::to_string(m_boundPort.load(std::memory_order_acquire)) +
					" (BrawlOnline v1 JSON protocol)");
			}

			while (m_running.load(std::memory_order_acquire))
			{
				const int ready = WaitReadableMs(ls, 50);
				if (ready <= 0)
					continue;
				if (!m_running.load(std::memory_order_acquire))
					break;
				sockaddr_in caddr{};
				SockLen clen = sizeof(caddr);
				SocketHandle client = ::accept(ls, reinterpret_cast<sockaddr*>(&caddr), &clen);
				if (client == kInvalidSock)
					continue;
				if (!m_running.load(std::memory_order_acquire))
				{
					CloseSock(client);
					break;
				}
				HandleClient(client);
			}

			CloseSock(ls);
		}

		std::atomic<bool> m_running{ false };
		std::atomic<uint16_t> m_boundPort{ 0u };
		std::atomic<intptr_t> m_clientSock{ -1 };
		std::thread m_serverThread;
		std::mutex m_lifecycleMtx;
#if defined(_WIN32)
		bool m_wsaStarted = false;
#endif
		LineHandler m_onLine;
		CancelHandler m_onCancel;
		QuitAfterReplyHandler m_onQuitAfterReply;
		LogHandler m_onLog;
	};
}
