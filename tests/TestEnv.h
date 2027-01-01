// SPDX-License-Identifier: GPL-2.0-or-later
// Cross-platform environment and loopback socket helpers shared across Cemu-Poyo CTests.
#pragma once

#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace TestEnv
{
	// Unset and empty both read as "".
	inline std::string Get(const char* name)
	{
#if defined(_WIN32)
		char* raw = nullptr;
		size_t len = 0u;
		if (_dupenv_s(&raw, &len, name) != 0 || !raw)
			return {};
		std::string value(raw);
		std::free(raw);
		return value;
#else
		const char* raw = std::getenv(name);
		return raw ? std::string(raw) : std::string{};
#endif
	}

	// A null or empty value removes the variable (matching Windows _putenv_s semantics).
	inline void Set(const char* name, const char* value)
	{
#if defined(_WIN32)
		_putenv_s(name, value ? value : "");
#else
		if (value && value[0])
			::setenv(name, value, 1);
		else
			::unsetenv(name);
#endif
	}
} // namespace TestEnv

namespace TestNet
{
#if defined(_WIN32)
	using Socket = SOCKET;
	inline constexpr Socket kInvalidSocket = INVALID_SOCKET;
	using SockLen = int;

	struct ScopedInit
	{
		bool ok = false;
		ScopedInit()
		{
			WSADATA wsa{};
			ok = (::WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
		}
		~ScopedInit()
		{
			if (ok)
				::WSACleanup();
		}
		ScopedInit(const ScopedInit&) = delete;
		ScopedInit& operator=(const ScopedInit&) = delete;
	};

	inline void CloseSocket(Socket s) noexcept
	{
		if (s != kInvalidSocket)
			::closesocket(s);
	}

	inline void SetRecvTimeoutMs(Socket s, int ms) noexcept
	{
		const DWORD tv = static_cast<DWORD>(ms);
		(void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
	}

	inline void SetSendTimeoutMs(Socket s, int ms) noexcept
	{
		const DWORD tv = static_cast<DWORD>(ms);
		(void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
	}

	inline void ShutdownBoth(Socket s) noexcept
	{
		if (s != kInvalidSocket)
			(void)::shutdown(s, SD_BOTH);
	}

	inline void SetNonBlocking(Socket s) noexcept
	{
		if (s != kInvalidSocket)
		{
			u_long nb = 1u;
			(void)::ioctlsocket(s, FIONBIO, &nb);
		}
	}
#else
	using Socket = int;
	inline constexpr Socket kInvalidSocket = -1;
	using SockLen = socklen_t;

	struct ScopedInit
	{
		bool ok = true;
		ScopedInit() = default;
		~ScopedInit() = default;
		ScopedInit(const ScopedInit&) = delete;
		ScopedInit& operator=(const ScopedInit&) = delete;
	};

	inline void CloseSocket(Socket s) noexcept
	{
		if (s >= 0)
			::close(s);
	}

	inline void SetRecvTimeoutMs(Socket s, int ms) noexcept
	{
		struct timeval tv{};
		tv.tv_sec = ms / 1000;
		tv.tv_usec = (ms % 1000) * 1000;
		(void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	}

	inline void SetSendTimeoutMs(Socket s, int ms) noexcept
	{
		struct timeval tv{};
		tv.tv_sec = ms / 1000;
		tv.tv_usec = (ms % 1000) * 1000;
		(void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	}

	inline void ShutdownBoth(Socket s) noexcept
	{
		if (s >= 0)
			(void)::shutdown(s, SHUT_RDWR);
	}

	inline void SetNonBlocking(Socket s) noexcept
	{
		if (s >= 0)
		{
			const int flags = ::fcntl(s, F_GETFL, 0);
			if (flags >= 0)
				(void)::fcntl(s, F_SETFL, flags | O_NONBLOCK);
		}
	}
#endif

	inline int SendAll(Socket s, const char* data, size_t len) noexcept
	{
		size_t off = 0u;
		while (off < len)
		{
			const int chunk = static_cast<int>((len - off) > 65536u ? 65536u : (len - off));
#if defined(_WIN32)
			const int n = ::send(s, data + off, chunk, 0);
#elif defined(MSG_NOSIGNAL)
			const int n = static_cast<int>(::send(s, data + off, static_cast<size_t>(chunk), MSG_NOSIGNAL));
#else
			const int n = static_cast<int>(::send(s, data + off, static_cast<size_t>(chunk), 0));
#endif
			if (n <= 0)
				return -1;
			off += static_cast<size_t>(n);
		}
		return static_cast<int>(off);
	}

	inline void DisableSigPipeOnSocket(Socket s) noexcept
	{
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
		int one = 1;
		(void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
		(void)s;
#endif
	}
} // namespace TestNet
