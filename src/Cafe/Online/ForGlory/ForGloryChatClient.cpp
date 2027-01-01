// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/ForGlory/ForGloryChatClient.h"
#include "Cafe/Online/ForGlory/ForGloryChatText.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"

#include <smash4_online/host.h>

#include <picojson.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#include <winhttp.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ForGloryOnline
{
namespace
{
	namespace CC = ChatCrypto;

	constexpr size_t kMaxPacketBytes = 8u * 1024u;
	constexpr size_t kMaxGroupIdBytes = 96u;
	constexpr size_t kMaxNameCodePoints = 32u;
	constexpr size_t kMaxNameBytes = 64u;
	constexpr size_t kMaxCodeBytes = 32u;
	constexpr size_t kMaxErrorBytes = 200u;
	constexpr size_t kMaxReasonBytes = 200u;
	constexpr size_t kMaxHiddenFileBytes = 64u * 1024u;
	constexpr size_t kMaxLines = 100u;
	constexpr size_t kMaxMembers = 8u;
	constexpr size_t kChatColorSlots = 4u;
	constexpr size_t kMaxHidden = 500u;
	constexpr size_t kMaxReportedMessages = 20u;
	constexpr size_t kMaxPending = 8u;
	constexpr size_t kMaxOutbox = 32u;
	constexpr size_t kMaxPastKeys = 8u;
	constexpr size_t kMaxReportMessagesBytes = kMaxPacketBytes - 1024u;
	constexpr size_t kSendBurst = 5u;
	constexpr auto kSendBurstWindow = std::chrono::seconds(5);
	constexpr size_t kSendPerMinute = 30u;
	constexpr uint32_t kMaxOutboxHeadRetries = 5u;
	constexpr auto kKeyResendInterval = std::chrono::seconds(3);
	constexpr auto kPendingKeyWaitTimeout = std::chrono::seconds(8);
	constexpr auto kDropLogInterval = std::chrono::seconds(2);
	constexpr auto kRejoinTimeout = std::chrono::seconds(100);
	constexpr auto kIgnorePollInterval = std::chrono::seconds(1);
	constexpr auto kTypingHeartbeatInterval = std::chrono::milliseconds(1500);
	constexpr auto kTypingPeerExpiry = std::chrono::milliseconds(3000);
	constexpr double kReceiveBurst = 8.0;
	constexpr double kReceivePerSecond = 1.5;

	bool IsEphemeralTypingCommandJson(std::string_view json) noexcept
	{
		return json.find("\"chat-typing\"") != std::string_view::npos;
	}

	std::string NormalizeUuidLower(std::string_view raw)
	{
		std::string out;
		out.reserve(raw.size());
		for (unsigned char c : raw)
		{
			if (c >= 'A' && c <= 'Z')
				out.push_back(static_cast<char>(c - 'A' + 'a'));
			else
				out.push_back(static_cast<char>(c));
		}
		return out;
	}

	uint64_t NowMonotonicMs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	bool IsValidUuid(std::string_view v) noexcept
	{
		if (v.size() != 36u)
			return false;
		for (size_t i = 0; i < v.size(); ++i)
		{
			const char c = v[i];
			if (i == 8u || i == 13u || i == 18u || i == 23u)
			{
				if (c != '-')
					return false;
			}
			else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
			{
				return false;
			}
		}
		return true;
	}

	bool IsValidGroupId(std::string_view v) noexcept
	{
		if (v.empty() || v.size() > kMaxGroupIdBytes)
			return false;
		return std::all_of(v.begin(), v.end(), [](char c) {
			return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
			       c == '.' || c == '_' || c == ':' || c == '+' || c == '-';
		});
	}

	const picojson::value* GetField(const picojson::object& o, const char* key)
	{
		const auto it = o.find(key);
		return (it == o.end()) ? nullptr : &it->second;
	}

	std::optional<std::string> GetStr(const picojson::object& o, const char* key, size_t maxBytes)
	{
		const picojson::value* v = GetField(o, key);
		if (!v || !v->is<std::string>())
			return std::nullopt;
		const std::string& s = v->get<std::string>();
		if (s.size() > maxBytes)
			return std::nullopt;
		return s;
	}

	std::optional<std::string> CleanBounded(std::string_view text, size_t maxCodePoints, size_t maxBytes)
	{
		auto cleaned = ChatText::Clean(text);
		if (!cleaned)
			return std::nullopt;
		std::string_view truncated = ChatText::Truncate(*cleaned, maxCodePoints, maxBytes);
		while (!truncated.empty() && truncated.back() == ' ')
			truncated.remove_suffix(1u);
		if (truncated.empty())
			return std::nullopt;
		return std::string(truncated);
	}

	std::string CleanOr(std::string_view text, size_t maxCodePoints, const char* fallback)
	{
		return CleanBounded(text, maxCodePoints, CC::kMaxTextBytes).value_or(std::string(fallback));
	}

	bool ReadSmallFile(const std::filesystem::path& path, size_t maxBytes, std::string& out)
	{
		std::error_code ec;
		if (!std::filesystem::exists(path, ec) || ec)
			return false;
		const uintmax_t sz = std::filesystem::file_size(path, ec);
		if (ec || sz > maxBytes)
			return false;
		std::ifstream f(path, std::ios::binary);
		if (!f)
			return false;
		std::ostringstream ss;
		ss << f.rdbuf();
		out = ss.str();
		return out.size() <= maxBytes;
	}

	bool WriteFileAtomically(const std::filesystem::path& path, std::string_view contents)
	{
		std::error_code ec;
		if (path.has_parent_path())
			std::filesystem::create_directories(path.parent_path(), ec);
		std::filesystem::path tmp = path;
		tmp += ".cemu.tmp";
		{
			std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
			if (!f)
				return false;
			f.write(contents.data(), static_cast<std::streamsize>(contents.size()));
			f.flush();
			if (!f)
				return false;
		}
#ifdef _WIN32
		const std::wstring wTmp = tmp.wstring();
		const std::wstring wDst = path.wstring();
		for (int attempt = 0; attempt < 8; ++attempt)
		{
			if (::MoveFileExW(wTmp.c_str(), wDst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0)
				return true;
			std::this_thread::yield();
		}
		std::filesystem::remove(tmp, ec);
		return false;
#else
		chmod(tmp.c_str(), 0600);
		std::filesystem::rename(tmp, path, ec);
		if (!ec)
			return true;
		std::filesystem::remove(tmp, ec);
		return false;
#endif
	}

	void WipeString(std::string& s) noexcept
	{
		if (!s.empty())
			CC::Wipe(s.data(), s.size());
		s.clear();
	}

	struct ScopedStringWiper
	{
		std::string& ref;
		~ScopedStringWiper() { WipeString(ref); }
	};

	bool IsValidConnToken(std::string_view token) noexcept
	{
		return CC::FromHexFixed<32>(token).has_value();
	}

	enum class ExclusiveCreateResult : uint8_t
	{
		Created,
		AlreadyExists,
		Failed,
	};

	ExclusiveCreateResult CreateFileExclusively(const std::filesystem::path& path, std::string_view contents)
	{
		std::error_code ec;
		if (path.has_parent_path())
			std::filesystem::create_directories(path.parent_path(), ec);
		std::filesystem::path tmp = path;
		tmp += ".cemu.tmp";
#ifdef _WIN32
		// Build a protected owner+SYSTEM-only DACL from byte 0 so the Ed25519 private seed is never
		// world-readable or inherited-Users-readable even on portable or shared folders.
		HANDLE hToken = nullptr;
		if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &hToken))
			return ExclusiveCreateResult::Failed;
		DWORD needed = 0;
		::GetTokenInformation(hToken, TokenUser, nullptr, 0, &needed);
		std::vector<uint8_t> tokenBuf(needed);
		PSECURITY_DESCRIPTOR sd = nullptr;
		std::wstring sddl;
		if (needed > 0u && ::GetTokenInformation(hToken, TokenUser, tokenBuf.data(), needed, &needed))
		{
			const auto* tu = reinterpret_cast<const TOKEN_USER*>(tokenBuf.data());
			LPWSTR sidStr = nullptr;
			if (::ConvertSidToStringSidW(tu->User.Sid, &sidStr) && sidStr)
			{
				sddl = std::wstring(L"D:P(A;;GA;;;") + sidStr + L")(A;;GA;;;SY)";
				::LocalFree(sidStr);
			}
		}
		::CloseHandle(hToken);
		if (sddl.empty() || !::ConvertStringSecurityDescriptorToSecurityDescriptorW(
			sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) || !sd)
		{
			return ExclusiveCreateResult::Failed;
		}

		SECURITY_ATTRIBUTES sa{};
		sa.nLength = sizeof(sa);
		sa.lpSecurityDescriptor = sd;
		sa.bInheritHandle = FALSE;

		const std::wstring wTmp = tmp.wstring();
		const std::wstring wDst = path.wstring();
		HANDLE hFile = ::CreateFileW(
			wTmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		::LocalFree(sd);
		if (hFile == INVALID_HANDLE_VALUE)
			return ExclusiveCreateResult::Failed;

		DWORD written = 0;
		const BOOL writeOk = ::WriteFile(
			hFile, contents.data(), static_cast<DWORD>(contents.size()), &written, nullptr);
		const BOOL flushOk = writeOk ? ::FlushFileBuffers(hFile) : FALSE;
		::CloseHandle(hFile);
		if (!writeOk || !flushOk || written != static_cast<DWORD>(contents.size()))
		{
			std::filesystem::remove(tmp, ec);
			return ExclusiveCreateResult::Failed;
		}
		// MoveFileExW without MOVEFILE_REPLACE_EXISTING preserves the protected DACL on NTFS and
		// never clobbers a key file created concurrently by the launcher.
		if (::MoveFileExW(wTmp.c_str(), wDst.c_str(), MOVEFILE_WRITE_THROUGH) != 0)
			return ExclusiveCreateResult::Created;
		const DWORD err = ::GetLastError();
		std::filesystem::remove(tmp, ec);
		return (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
			? ExclusiveCreateResult::AlreadyExists
			: ExclusiveCreateResult::Failed;
#else
		// Create temp file directly with mode 0600 (zero world-readable window), then link exclusively.
		const int tmpFd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (tmpFd < 0)
			return ExclusiveCreateResult::Failed;
		const ssize_t tmpWrote = ::write(tmpFd, contents.data(), contents.size());
		::close(tmpFd);
		if (tmpWrote != static_cast<ssize_t>(contents.size()))
		{
			::unlink(tmp.c_str());
			return ExclusiveCreateResult::Failed;
		}
		const int rc = ::link(tmp.c_str(), path.c_str());
		const int err = (rc == 0) ? 0 : errno;
		::unlink(tmp.c_str());
		if (rc == 0)
			return ExclusiveCreateResult::Created;
		if (err == EEXIST)
			return ExclusiveCreateResult::AlreadyExists;
		const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
		if (fd < 0)
			return (errno == EEXIST) ? ExclusiveCreateResult::AlreadyExists : ExclusiveCreateResult::Failed;
		const ssize_t wrote = ::write(fd, contents.data(), contents.size());
		::close(fd);
		return (wrote == static_cast<ssize_t>(contents.size()))
			? ExclusiveCreateResult::Created
			: ExclusiveCreateResult::Failed;
#endif
	}

	std::optional<CC::Key32> ReadIdentityFile(const std::filesystem::path& path)
	{
		std::string text;
		std::optional<CC::Key32> seed;
		if (ReadSmallFile(path, 256u, text))
		{
			while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
				text.pop_back();
			seed = CC::FromHexFixed<32>(text);
		}
		CC::Wipe(text.data(), text.size());
		return seed;
	}

#ifdef _WIN32
	std::wstring Utf8ToWide(std::string_view s)
	{
		if (s.empty())
			return {};
		const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
		if (n <= 0)
			return {};
		std::wstring w(static_cast<size_t>(n), L'\0');
		::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
		return w;
	}

	void HardenWinHttpHandles(HINTERNET hSession, HINTERNET hReq, bool isHttps)
	{
		if (hSession && isHttps)
		{
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
			constexpr DWORD kTls13Flag = 0x00002000u;
#else
			constexpr DWORD kTls13Flag = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
			DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | kTls13Flag;
			if (!::WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos)))
			{
				protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
				(void)::WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
			}
		}
		if (hReq)
		{
			// Never follow HTTP 3xx redirects so playKey / X-Chat-Conn-Token cannot leak to third parties.
			DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
			(void)::WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));
			DWORD disableFlags = WINHTTP_DISABLE_REDIRECTS;
			(void)::WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disableFlags, sizeof(disableFlags));
		}
	}

	struct CrackedHttpUrl
	{
		std::wstring host;
		std::wstring target;
		INTERNET_PORT port = 443;
		bool isHttps = true;
	};

	std::optional<CrackedHttpUrl> CrackAllowedUrl(const std::string& url)
	{
		if (!smash4_online::is_allowed_https_endpoint(url))
			return std::nullopt;
		const std::wstring wUrl = Utf8ToWide(url);
		URL_COMPONENTSW uc{};
		uc.dwStructSize = sizeof(uc);
		wchar_t hostBuf[256]{};
		wchar_t pathBuf[2048]{};
		wchar_t extraBuf[1024]{};
		uc.lpszHostName = hostBuf;
		uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
		uc.lpszUrlPath = pathBuf;
		uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
		uc.lpszExtraInfo = extraBuf;
		uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extraBuf));
		if (!::WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc) ||
		    (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS))
		{
			return std::nullopt;
		}
		CrackedHttpUrl out{};
		out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
		out.target.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
		if (out.target.empty())
			out.target = L"/";
		if (uc.dwExtraInfoLength > 0u)
			out.target.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
		out.port = uc.nPort;
		out.isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
		return out;
	}
#endif

	std::string NormalizeStaffBadgeTier(const std::optional<std::string>& raw)
	{
		if (!raw)
			return {};
		std::string lower;
		lower.reserve(raw->size());
		for (unsigned char c : *raw)
			lower.push_back(static_cast<char>(std::tolower(c)));
		if (lower == "owner" || lower == "dev" || lower == "gm")
			return lower;
		return {};
	}

	struct ParsedMember
	{
		std::string uid;
		std::string name;
		std::string code;
		std::string staffBadge;
		CC::Key32 idKey{};
		std::optional<CC::Key32> kx;
		std::optional<CC::Sig64> kxSig;
	};

	std::optional<std::vector<ParsedMember>> ParseMembersArray(const picojson::value* v)
	{
		if (!v || !v->is<picojson::array>())
			return std::nullopt;
		const auto& arr = v->get<picojson::array>();
		if (arr.empty() || arr.size() > kMaxMembers)
			return std::nullopt;
		std::vector<ParsedMember> out;
		out.reserve(arr.size());
		for (const picojson::value& mv : arr)
		{
			if (!mv.is<picojson::object>())
				return std::nullopt;
			const auto& mo = mv.get<picojson::object>();
			const auto uid = GetStr(mo, "uid", 36u);
			const auto name = GetStr(mo, "displayName", kMaxNameBytes);
			const auto code = GetStr(mo, "connectCode", kMaxCodeBytes);
			const auto idKeyHex = GetStr(mo, "idKey", 64u);
			if (!uid || !IsValidUuid(*uid) || !name || !code || !idKeyHex)
				return std::nullopt;
			const bool duplicate = std::any_of(out.begin(), out.end(),
				[&](const ParsedMember& existing) { return existing.uid == *uid; });
			if (duplicate)
				return std::nullopt;
			const auto idKey = CC::FromHexFixed<32>(*idKeyHex);
			if (!idKey)
				return std::nullopt;

			ParsedMember m{};
			m.uid = *uid;
			m.name = CleanOr(*name, kMaxNameCodePoints, "?");
			m.code = CleanOr(*code, kMaxNameCodePoints, "");
			m.staffBadge = NormalizeStaffBadgeTier(GetStr(mo, "staffBadge", 16u));
			m.idKey = *idKey;

			const picojson::value* kxVal = GetField(mo, "kx");
			const picojson::value* kxSigVal = GetField(mo, "kxSig");
			if (kxVal && kxVal->is<std::string>() && kxSigVal && kxSigVal->is<std::string>())
			{
				m.kx = CC::FromHexFixed<32>(kxVal->get<std::string>());
				m.kxSig = CC::FromHexFixed<64>(kxSigVal->get<std::string>());
				if (!m.kx || !m.kxSig)
					return std::nullopt;
			}
			out.push_back(std::move(m));
		}
		return out;
	}
} // namespace

ChatClient::~ChatClient()
{
	Shutdown();
}

void ChatClient::SetLogCallback(LogCallback cb)
{
	std::lock_guard lk(m_mtx);
	m_logCb = std::move(cb);
}

void ChatClient::EmitLog(const std::string& msg) const
{
	LogCallback cb;
	{
		std::lock_guard lk(m_mtx);
		cb = m_logCb;
	}
	if (cb)
		cb(msg);
}

void ChatClient::EmitDropLogLocked(const char* reason, uint64_t count, std::string& pendingLogOut)
{
	const auto now = Clock::now();
	if (m_lastDropLogAt.time_since_epoch().count() != 0 && (now - m_lastDropLogAt) < kDropLogInterval)
		return;
	m_lastDropLogAt = now;
	pendingLogOut = std::string("[ForGlory:Chat] dropped incoming packet (reason=") + reason +
		", count=" + std::to_string(count) + ")";
}

void ChatClient::Configure(const std::filesystem::path& onlineDir,
                           std::string uid,
                           std::string playKey,
                           std::string baseUrl,
                           std::string appVersion,
                           bool startTransport)
{
	StopTransport();
	m_stopRequested.store(false, std::memory_order_release);
	std::string skipLog;
	{
		std::lock_guard lk(m_mtx);
		while (!baseUrl.empty() && baseUrl.back() == '/')
			baseUrl.pop_back();
		const bool dirChanged = (m_onlineDir != onlineDir);
		m_onlineDir = onlineDir;
		m_localUid = NormalizeUuidLower(uid);
		WipeString(m_playKey);
		m_playKey = std::move(playKey);
		m_baseUrl = std::move(baseUrl);
		m_appVersion = appVersion.empty() ? std::string(kDefaultClientVersion) : std::move(appVersion);
		WipeString(m_connToken);
		m_streamReady = false;
		m_outboxHeadFailCount = 0u;
		if (dirChanged)
		{
			m_identity.reset();
			m_identityHex.clear();
			m_hiddenLoaded = false;
			m_hidden.clear();
			m_hiddenStamp = {};
		}
		LoadIdentityLocked();
		LoadHiddenLocked();
		const bool uidOk = IsValidUuid(m_localUid);
		const bool keyOk = !m_playKey.empty();
		const bool urlOk = !m_baseUrl.empty();
		const bool idOk = !m_identityHex.empty();
		if (startTransport && uidOk && keyOk && urlOk && idOk)
		{
			StartTransportLocked();
		}
		else if (startTransport)
		{
			skipLog = std::string("[ForGlory:Chat] transport not started (uidOk=") + (uidOk ? "1" : "0") +
				", playKeyOk=" + (keyOk ? "1" : "0") +
				", baseUrlOk=" + (urlOk ? "1" : "0") +
				", idKeyOk=" + (idOk ? "1" : "0") + ")";
		}
	}
	if (!skipLog.empty())
		EmitLog(skipLog);
}

void ChatClient::Shutdown()
{
	StopTransport();
	std::lock_guard lk(m_mtx);
	WipeKeysLocked();
	m_kind = GroupKind::None;
	m_group.clear();
	m_you.clear();
	m_members.clear();
	m_seq = 0;
	m_keySentAt.reset();
	m_pending.clear();
	m_outbox.clear();
	m_outboxHeadFailCount = 0u;
	m_lines.clear();
	WipeString(m_playKey);
	WipeString(m_connToken);
	m_streamReady = false;
	m_serverSupportsTyping = false;
	ClearLocalTypingLocked();
	m_rejoinDue = false;
	m_rejoinSentAt.reset();
	m_identity.reset();
	m_identityHex.clear();
	++m_serial;
}

void ChatClient::ResetForTesting(const std::filesystem::path& onlineDir, const std::string& localUid)
{
	StopTransport();
	m_stopRequested.store(false, std::memory_order_release);
	std::lock_guard lk(m_mtx);
	WipeKeysLocked();
	m_onlineDir = onlineDir;
	m_localUid = NormalizeUuidLower(localUid);
	WipeString(m_playKey);
	m_baseUrl.clear();
	WipeString(m_connToken);
	m_streamReady = false;
	m_serverSupportsTyping = true;
	ClearLocalTypingLocked();
	m_identity.reset();
	m_identityHex.clear();
	m_kind = GroupKind::None;
	m_group.clear();
	m_you.clear();
	m_members.clear();
	m_seq = 0;
	m_keySentAt.reset();
	m_pending.clear();
	m_outbox.clear();
	m_outboxHeadFailCount = 0u;
	m_sentTimes.clear();
	m_lines.clear();
	m_nextLineId = 1;
	m_serial = 1;
	m_lastMessageMs = 0;
	m_rejoinDue = false;
	m_rejoinSentAt.reset();
	m_postSetGraceGroup.clear();
	m_postSetGraceExpiresAt.reset();
	m_hiddenLoaded = false;
	m_hidden.clear();
	m_hiddenStamp = {};
	m_counters = {};
}

std::string ChatClient::IdentityPublicKeyHex()
{
	std::lock_guard lk(m_mtx);
	LoadIdentityLocked();
	return m_identityHex;
}

std::string ChatClient::BuildHelloJson()
{
	std::lock_guard lk(m_mtx);
	LoadIdentityLocked();
	picojson::object user;
	user["uid"] = picojson::value(m_localUid);
	user["playKey"] = picojson::value(m_playKey);
	picojson::object o;
	o["type"] = picojson::value("hello");
	o["user"] = picojson::value(user);
	o["appVersion"] = picojson::value(m_appVersion);
	o["platform"] = picojson::value("win");
	o["maxGroupMembers"] = picojson::value(static_cast<double>(kMaxMembers));
	if (!m_identityHex.empty())
		o["chatKey"] = picojson::value(m_identityHex);
	return picojson::value(o).serialize();
}

void ChatClient::LoadIdentityLocked()
{
	if (m_identity || m_onlineDir.empty())
		return;
	const std::filesystem::path path = m_onlineDir / "chat-identity.key";
	std::optional<CC::Key32> seed;
	std::error_code ec;
	for (int attempt = 0; attempt < 2 && !seed; ++attempt)
	{
		if (std::filesystem::exists(path, ec) && !ec)
		{
			seed = ReadIdentityFile(path);
			if (seed)
				break;
			std::filesystem::path badPath = path;
			badPath += ".bad";
			std::filesystem::rename(path, badPath, ec);
		}
		CC::Key32 fresh = CC::RandomKey32();
		std::string hex = CC::ToHex(fresh) + "\n";
		const auto created = CreateFileExclusively(path, hex);
		CC::Wipe(hex.data(), hex.size());
		if (created == ExclusiveCreateResult::Created)
			seed = fresh;
		CC::Wipe(fresh.data(), fresh.size());
		if (created == ExclusiveCreateResult::Failed)
			break;
	}
	if (!seed)
		return;
	m_identity = std::make_unique<CC::Identity>(*seed);
	CC::Wipe(seed->data(), seed->size());
	m_identityHex = CC::ToHex(m_identity->PublicKey());
}

void ChatClient::RefreshHiddenLocked(bool always)
{
	if (m_onlineDir.empty())
		return;
	const std::filesystem::path path = m_onlineDir / "chat-hidden.json";
	FileStamp stamp{};
	std::error_code ec;
	if (std::filesystem::exists(path, ec) && !ec)
	{
		const auto mtime = std::filesystem::last_write_time(path, ec);
		if (!ec)
		{
			const auto sz = std::filesystem::file_size(path, ec);
			if (!ec)
			{
				stamp.exists = true;
				stamp.mtime = mtime;
				stamp.size = sz;
			}
		}
	}
	if (m_hiddenLoaded && !always && stamp == m_hiddenStamp)
		return;
	m_hiddenLoaded = true;
	std::set<std::string> parsed;
	if (stamp.exists)
	{
		std::string text;
		if (!ReadSmallFile(path, kMaxHiddenFileBytes, text) || !Hygiene::ValidateJsonNestingDepth(text))
			return;
		picojson::value root;
		if (!picojson::parse(root, text).empty() || !root.is<picojson::object>())
			return;
		const picojson::value* list = GetField(root.get<picojson::object>(), "hidden");
		if (!list || !list->is<picojson::array>())
			return;
		for (const picojson::value& v : list->get<picojson::array>())
		{
			if (parsed.size() >= kMaxHidden)
				break;
			if (v.is<std::string>() && IsValidUuid(v.get<std::string>()))
				parsed.insert(v.get<std::string>());
		}
	}
	m_hiddenStamp = stamp;
	if (parsed != m_hidden)
	{
		m_hidden = std::move(parsed);
		++m_serial;
	}
}

void ChatClient::LoadHiddenLocked()
{
	if (!m_hiddenLoaded)
		RefreshHiddenLocked(false);
}

void ChatClient::SaveHiddenLocked()
{
	if (m_onlineDir.empty())
		return;
	picojson::array arr;
	for (const std::string& uid : m_hidden)
		arr.emplace_back(uid);
	picojson::object o;
	o["hidden"] = picojson::value(arr);
	const std::filesystem::path path = m_onlineDir / "chat-hidden.json";
	(void)WriteFileAtomically(path, picojson::value(o).serialize(true));
	std::error_code ec;
	m_hiddenStamp = {};
	if (std::filesystem::exists(path, ec) && !ec)
	{
		const auto mt = std::filesystem::last_write_time(path, ec);
		if (!ec)
		{
			const auto sz = std::filesystem::file_size(path, ec);
			if (!ec)
			{
				m_hiddenStamp.exists = true;
				m_hiddenStamp.mtime = mt;
				m_hiddenStamp.size = sz;
			}
		}
	}
}

void ChatClient::WipeKeysLocked()
{
	if (m_key)
		CC::Wipe(m_key->secret.data(), m_key->secret.size());
	m_key.reset();
	for (MemberState& m : m_members)
	{
		if (m.pair)
			CC::Wipe(m.pair->data(), m.pair->size());
		m.pair.reset();
	}
}

void ChatClient::LeaveLocked()
{
	m_postSetGraceGroup.clear();
	m_postSetGraceExpiresAt.reset();
	ClearLocalTypingLocked();
	PruneTypingOutboxLocked();
	if (m_kind == GroupKind::None)
		return;
	WipeKeysLocked();
	m_kind = GroupKind::None;
	m_group.clear();
	m_you.clear();
	m_members.clear();
	m_seq = 0;
	m_keySentAt.reset();
	m_pending.clear();
	m_lines.clear();
	m_rejoinDue = false;
	m_rejoinSentAt.reset();
	++m_serial;
}

void ChatClient::LeaveMatchGroupLocked()
{
	m_postSetGraceGroup.clear();
	m_postSetGraceExpiresAt.reset();
	if (m_kind != GroupKind::Match)
		return;
	picojson::object o;
	o["type"] = picojson::value("chat-leave");
	o["group"] = picojson::value(m_group);
	QueueOutboxLocked(picojson::value(o).serialize());
	LeaveLocked();
}

bool ChatClient::IsPostSetGraceExpiredLocked(Clock::time_point now) const noexcept
{
	if (!m_postSetGraceExpiresAt)
		return false;
	if (m_kind != GroupKind::Match || m_group != m_postSetGraceGroup)
		return false;
	return now >= *m_postSetGraceExpiresAt;
}

bool ChatClient::TickPostSetGraceLocked(Clock::time_point now)
{
	if (!m_postSetGraceExpiresAt)
		return false;
	if (m_kind != GroupKind::Match || m_group != m_postSetGraceGroup)
	{
		m_postSetGraceGroup.clear();
		m_postSetGraceExpiresAt.reset();
		return false;
	}
	if (now < *m_postSetGraceExpiresAt)
		return false;
	LeaveMatchGroupLocked();
	return true;
}

void ChatClient::AwaitRejoinLocked()
{
	if (!m_rejoinDue && !m_rejoinSentAt)
		AddSystemLineLocked("Lost the connection to the server. Reconnecting...");
	m_rejoinDue = true;
	m_rejoinSentAt.reset();
	m_keySentAt.reset();
	for (MemberState& m : m_members)
	{
		if (m.kx)
		{
			m.pastKeys.erase(
				std::remove_if(m.pastKeys.begin(), m.pastKeys.end(),
					[&](const auto& e) { return e.first == *m.kx; }),
				m.pastKeys.end());
			m.pastKeys.emplace_back(*m.kx, m.lastSeq);
			if (m.pastKeys.size() > kMaxPastKeys)
				m.pastKeys.erase(m.pastKeys.begin());
		}
		m.kx.reset();
		if (m.pair)
			CC::Wipe(m.pair->data(), m.pair->size());
		m.pair.reset();
		m.lastSeq = 0;
		m.typingExpiresAt.reset();
	}
	ClearLocalTypingLocked();
	++m_serial;
}

void ChatClient::AddLineLocked(StoredLine line)
{
	line.view.id = m_nextLineId++;
	if (line.view.kind != 2u)
		m_lastMessageMs = NowMonotonicMs();
	m_lines.push_back(std::move(line));
	while (m_lines.size() > kMaxLines)
		m_lines.pop_front();
	++m_serial;
}

void ChatClient::AddSystemLineLocked(std::string text)
{
	StoredLine l{};
	l.view.kind = 2u;
	l.view.text = std::move(text);
	AddLineLocked(std::move(l));
}

void ChatClient::QueueOutboxLocked(const std::string& json)
{
	if (m_outbox.size() >= kMaxOutbox)
		return;
	m_outbox.push_back(json);
	m_outboxCv.notify_one();
}

void ChatClient::PruneTypingOutboxLocked()
{
	m_outbox.erase(
		std::remove_if(m_outbox.begin(), m_outbox.end(), [](const std::string& entry) {
			return IsEphemeralTypingCommandJson(entry);
		}),
		m_outbox.end());
}

void ChatClient::QueueTypingOutboxLocked(const std::string& json)
{
	PruneTypingOutboxLocked();
	QueueOutboxLocked(json);
}

void ChatClient::ClearLocalTypingLocked()
{
	m_localTypingActive = false;
	m_lastTypingSentAt.reset();
	m_lastTypingSentGroup.clear();
}

void ChatClient::QueueKeyLocked(Clock::time_point now)
{
	if (!m_key || !m_identity)
		return;
	if (m_keySentAt && (now - *m_keySentAt) < kKeyResendInterval)
		return;
	const CC::Sig64 sig = m_identity->Sign(CC::KxSigMessage(m_group, m_key->publicKey));
	picojson::object o;
	o["type"] = picojson::value("chat-key");
	o["group"] = picojson::value(m_group);
	o["kx"] = picojson::value(CC::ToHex(m_key->publicKey));
	o["sig"] = picojson::value(CC::ToHex(sig));
	QueueOutboxLocked(picojson::value(o).serialize());
	m_keySentAt = now;
}

void ChatClient::QueueRejoinLocked(Clock::time_point now)
{
	picojson::array uids;
	for (const MemberState& m : m_members)
		uids.emplace_back(m.uid);
	picojson::object o;
	o["type"] = picojson::value("chat-rejoin");
	o["group"] = picojson::value(m_group);
	o["members"] = picojson::value(uids);
	QueueOutboxLocked(picojson::value(o).serialize());
	m_rejoinDue = false;
	m_rejoinSentAt = now;
}

ChatClient::MemberState* ChatClient::FindMemberLocked(std::string_view uid)
{
	for (auto& m : m_members)
	{
		if (m.uid == uid)
			return &m;
	}
	return nullptr;
}

const ChatClient::MemberState* ChatClient::FindMemberLocked(std::string_view uid) const
{
	for (const auto& m : m_members)
	{
		if (m.uid == uid)
			return &m;
	}
	return nullptr;
}

int ChatClient::ColorOfLocked(std::string_view uid) const
{
	for (size_t i = 0; i < m_members.size(); ++i)
	{
		if (m_members[i].uid == uid)
			return static_cast<int>(i % kChatColorSlots);
	}
	return 0;
}

bool ChatClient::AnyReaderLocked() const
{
	return std::any_of(m_members.begin(), m_members.end(),
		[](const MemberState& m) { return m.pair.has_value(); });
}

bool ChatClient::HasOtherMemberAwaitingKeyLocked() const
{
	if (m_kind == GroupKind::None || m_rejoinDue || m_rejoinSentAt)
		return false;
	return std::any_of(m_members.begin(), m_members.end(),
		[this](const MemberState& m) { return m.uid != m_you && !m.pair; });
}

std::string ChatClient::CodeLocked() const
{
	if (m_kind == GroupKind::Room)
	{
		const std::string_view g = m_group;
		const size_t a = g.find('-');
		const size_t b = (a == std::string_view::npos) ? a : g.find('-', a + 1u);
		return (b == std::string_view::npos) ? std::string{} : std::string(g.substr(a + 1u, b - a - 1u));
	}
	for (const MemberState& m : m_members)
	{
		if (m.uid != m_you)
			return m.code;
	}
	return {};
}

std::string ChatClient::TitleLocked() const
{
	if (m_kind == GroupKind::Room)
	{
		const std::string code = CodeLocked();
		return code.empty() ? std::string("Room") : ("Room " + code);
	}
	for (const MemberState& m : m_members)
	{
		if (m.uid != m_you)
			return m.code.empty() ? m.name : (m.name + " (" + m.code + ")");
	}
	return "Chat";
}

std::string ChatClient::NameOfLocked(std::string_view uid) const
{
	const MemberState* m = FindMemberLocked(uid);
	return m ? m->name : std::string("that player");
}

void ChatClient::ProcessPendingLocked(Clock::time_point now)
{
	if (m_pending.empty())
		return;
	if (m_kind == GroupKind::None || !m_identity)
	{
		m_pending.clear();
		return;
	}
	if (!AnyReaderLocked())
	{
		if (HasOtherMemberAwaitingKeyLocked())
		{
			if ((now - m_pending.front().queuedAt) < kPendingKeyWaitTimeout)
				return;
			m_pending.clear();
			AddSystemLineLocked("Nobody can read chat yet.");
			return;
		}
		m_pending.clear();
		AddSystemLineLocked("Nobody can read chat yet.");
		return;
	}
	while (!m_pending.empty())
	{
		std::string text = std::move(m_pending.front().text);
		m_pending.pop_front();
		if (m_kind == GroupKind::None || !m_identity)
			break;
		const uint64_t seq = ++m_seq;
		const CC::Sig64 sig = m_identity->Sign(CC::MessageSigMessage(m_group, m_you, seq, text));
		const std::vector<uint8_t> plain = CC::EncodePlaintext(seq, sig, text);
		picojson::object boxes;
		for (const MemberState& m : m_members)
		{
			if (m.uid == m_you || !m.pair)
				continue;
			const std::vector<uint8_t> box = CC::Seal(
				*m.pair, CC::RandomNonce(), CC::AssociatedData(m_group, m_you, m.uid), plain);
			boxes[m.uid] = picojson::value(CC::ToHex(box));
		}
		if (boxes.empty())
		{
			AddSystemLineLocked("Nobody can read chat yet.");
			continue;
		}
		picojson::object o;
		o["type"] = picojson::value("chat-send");
		o["group"] = picojson::value(m_group);
		o["boxes"] = picojson::value(boxes);
		QueueOutboxLocked(picojson::value(o).serialize());
		++m_counters.sent;
	}
}

bool ChatClient::OnServerMessage(const std::string& packet)
{
	return OnServerMessageAt(packet, Clock::now());
}

bool ChatClient::OnServerMessageAtForTest(const std::string& packet, Clock::time_point now)
{
	return OnServerMessageAt(packet, now);
}

bool ChatClient::OnServerMessageAt(const std::string& packet, Clock::time_point now)
{
	if (packet.empty() || packet.size() > kMaxPacketBytes)
		return false;
	if (!Hygiene::ValidateJsonNestingDepth(packet))
		return false;
	picojson::value root;
	if (!picojson::parse(root, packet).empty() || !root.is<picojson::object>())
		return false;
	const auto& o = root.get<picojson::object>();
	const auto type = GetStr(o, "type", 32u);
	if (!type)
		return false;
	if (*type == "ping")
		return true;
	if (!type->starts_with("chat-"))
		return false;

	std::string dropLog;
	bool handled = true;
	{
	std::lock_guard lk(m_mtx);
	++m_counters.received;

	if (*type == "chat-hello-ok")
	{
		const auto token = GetStr(o, "connToken", 64u);
		if (!token || !IsValidConnToken(*token))
		{
			++m_counters.dropJson;
			EmitDropLogLocked("hello_ok_bad_token", m_counters.dropJson, dropLog);
			goto done_on_server_msg;
		}
		WipeString(m_connToken);
		m_connToken = *token;
		m_streamReady = true;
		const picojson::value* typingCap = GetField(o, "typingSupported");
		m_serverSupportsTyping = (typingCap != nullptr && typingCap->is<bool>() && typingCap->get<bool>());
		ClearLocalTypingLocked();
		if (m_kind == GroupKind::Match && m_rejoinDue)
			QueueRejoinLocked(now);
		else if (m_kind != GroupKind::None && m_key)
			QueueKeyLocked(now);
		m_outboxCv.notify_one();
		goto done_on_server_msg;
	}

	if (*type == "chat-group")
	{
		const picojson::value* g = GetField(o, "group");
		if (!g || g->is<picojson::null>())
		{
			LeaveLocked();
			goto done_on_server_msg;
		}
		const auto group = GetStr(o, "group", kMaxGroupIdBytes);
		const auto kindName = GetStr(o, "kind", 8u);
		const auto you = GetStr(o, "you", 36u);
		const auto parsed = ParseMembersArray(GetField(o, "members"));
		const GroupKind kind = (kindName == "room") ? GroupKind::Room
			: ((kindName == "match") ? GroupKind::Match : GroupKind::None);
		if (!group || !IsValidGroupId(*group) || kind == GroupKind::None || !you || NormalizeUuidLower(*you) != m_localUid || !parsed)
		{
			++m_counters.badGroups;
			EmitDropLogLocked("bad_group", m_counters.badGroups, dropLog);
			goto done_on_server_msg;
		}
		const size_t myCount = static_cast<size_t>(std::count_if(parsed->begin(), parsed->end(),
			[&](const ParsedMember& pm) { return pm.uid == m_localUid; }));
		if (myCount != 1u)
		{
			++m_counters.badGroups;
			return true;
		}
		LoadIdentityLocked();
		if (!m_identity)
			return true;

		const bool fresh = (m_kind == GroupKind::None || *group != m_group);
		if (!fresh && (m_rejoinSentAt || m_rejoinDue))
		{
			m_rejoinDue = false;
			m_rejoinSentAt.reset();
			AddSystemLineLocked("Reconnected.");
		}
		if (fresh)
		{
			RefreshHiddenLocked(false);
			LeaveLocked();
			m_kind = kind;
			m_group = *group;
			m_you = m_localUid;
			m_key = CC::NewGroupKey();
			++m_counters.groups;
		}

		std::vector<MemberState> next;
		next.reserve(parsed->size());
		for (const ParsedMember& p : *parsed)
		{
			MemberState m{};
			if (const MemberState* old = FindMemberLocked(p.uid))
				m = *old;
			const bool isMe = (p.uid == m_localUid);
			if (!isMe && m.uid.empty())
			{
				m.refilled = now;
				m.tokens = kReceiveBurst;
				if (!fresh)
					AddSystemLineLocked(p.name + " joined");
			}
			m.uid = p.uid;
			m.name = p.name;
			m.code = p.code;
			m.staffBadge = p.staffBadge;
			if (m.idKey != p.idKey)
			{
				m.kx.reset();
				if (m.pair)
					CC::Wipe(m.pair->data(), m.pair->size());
				m.pair.reset();
				m.lastSeq = 0;
				m.pastKeys.clear();
				m.idKey = p.idKey;
			}

			std::optional<CC::Key32> verifiedKx;
			if (p.kx && p.kxSig && CC::Verify(p.idKey, *p.kxSig, CC::KxSigMessage(m_group, *p.kx)))
				verifiedKx = p.kx;
			else if (p.kx)
				++m_counters.badKeys;

			if (verifiedKx != m.kx)
			{
				if (m.kx)
				{
					m.pastKeys.erase(
						std::remove_if(m.pastKeys.begin(), m.pastKeys.end(),
							[&](const auto& e) { return e.first == *m.kx; }),
						m.pastKeys.end());
					m.pastKeys.emplace_back(*m.kx, m.lastSeq);
					if (m.pastKeys.size() > kMaxPastKeys)
						m.pastKeys.erase(m.pastKeys.begin());
				}
				m.kx = verifiedKx;
				if (m.pair)
					CC::Wipe(m.pair->data(), m.pair->size());
				m.pair.reset();
				m.lastSeq = 0;
				if (verifiedKx)
				{
					for (const auto& [oldK, oldSeq] : m.pastKeys)
					{
						if (oldK == *verifiedKx)
						{
							m.lastSeq = oldSeq;
							break;
						}
					}
					if (!isMe)
					{
						m.pair = CC::PairKey(*m_key, *verifiedKx, m_group);
						if (!m.pair)
							++m_counters.badKeys;
					}
				}
			}
			next.push_back(std::move(m));
		}

		if (!fresh)
		{
			for (const MemberState& old : m_members)
			{
				const bool stillPresent = std::any_of(next.begin(), next.end(),
					[&](const MemberState& nm) { return nm.uid == old.uid; });
				if (old.uid != m_localUid && !stillPresent)
					AddSystemLineLocked(old.name + " left");
			}
		}
		for (MemberState& old : m_members)
		{
			const bool stillPresent = std::any_of(next.begin(), next.end(),
				[&](const MemberState& nm) { return nm.uid == old.uid; });
			if (old.pair && !stillPresent)
				CC::Wipe(old.pair->data(), old.pair->size());
		}
		m_members = std::move(next);

		const MemberState* me = FindMemberLocked(m_localUid);
		if (me && (!me->kx || *me->kx != m_key->publicKey))
			QueueKeyLocked(now);
		ProcessPendingLocked(now);
		++m_serial;
		return true;
	}

	if (*type == "chat-msg")
	{
		const auto group = GetStr(o, "group", kMaxGroupIdBytes);
		const auto from = GetStr(o, "from", 36u);
		const auto boxHex = GetStr(o, "box", 2u * CC::kMaxBoxBytes);
		if (!group || !from || !boxHex)
		{
			++m_counters.dropJson;
			EmitDropLogLocked("msg_bad_json", m_counters.dropJson, dropLog);
			goto done_on_server_msg;
		}
		MemberState* m = (m_kind == GroupKind::None || *group != m_group) ? nullptr : FindMemberLocked(*from);
		if (!m || m->uid == m_you || !m->pair)
		{
			++m_counters.dropMember;
			EmitDropLogLocked("msg_no_pair_or_member", m_counters.dropMember, dropLog);
			goto done_on_server_msg;
		}
		const auto box = CC::FromHex(*boxHex, CC::kMaxBoxBytes);
		if (!box)
		{
			++m_counters.dropBox;
			EmitDropLogLocked("msg_bad_box_hex", m_counters.dropBox, dropLog);
			goto done_on_server_msg;
		}
		const auto plain = CC::Open(*m->pair, CC::AssociatedData(m_group, m->uid, m_you), *box);
		if (!plain)
		{
			++m_counters.dropBox;
			EmitDropLogLocked("msg_aead_open_failed", m_counters.dropBox, dropLog);
			goto done_on_server_msg;
		}
		const auto decoded = CC::DecodePlaintext(*plain);
		if (!decoded)
		{
			++m_counters.dropPlaintext;
			EmitDropLogLocked("msg_bad_plaintext", m_counters.dropPlaintext, dropLog);
			goto done_on_server_msg;
		}
		if (decoded->seq <= m->lastSeq)
		{
			++m_counters.dropReplay;
			goto done_on_server_msg;
		}
		if (!CC::Verify(m->idKey, decoded->signature,
		                CC::MessageSigMessage(m_group, m->uid, decoded->seq, decoded->text)))
		{
			++m_counters.dropSignature;
			EmitDropLogLocked("msg_bad_signature", m_counters.dropSignature, dropLog);
			goto done_on_server_msg;
		}
		m->lastSeq = decoded->seq;

		const double elapsed = std::chrono::duration<double>(now - m->refilled).count();
		m->tokens = std::min<double>(kReceiveBurst, m->tokens + std::max(0.0, elapsed) * kReceivePerSecond);
		m->refilled = now;
		if (m->tokens < 1.0)
		{
			++m_counters.dropRate;
			goto done_on_server_msg;
		}
		m->tokens -= 1.0;

		auto cleaned = CleanBounded(decoded->text, ChatText::kMaxMessageCodePoints, CC::kMaxTextBytes);
		if (!cleaned)
		{
			++m_counters.dropText;
			goto done_on_server_msg;
		}
		++m_counters.accepted;
		m->typingExpiresAt.reset();
		StoredLine l{};
		l.view.kind = 0u;
		l.view.uid = m->uid;
		l.view.sender = m->name;
		l.view.text = std::move(*cleaned);
		l.view.color = ColorOfLocked(m->uid);
		l.view.staffBadge = m->staffBadge;
		l.seq = decoded->seq;
		l.sig = decoded->signature;
		l.raw = decoded->text;
		AddLineLocked(std::move(l));
		goto done_on_server_msg;
	}

	if (*type == "chat-typing")
	{
		const auto group = GetStr(o, "group", kMaxGroupIdBytes);
		const auto from = GetStr(o, "from", 36u);
		const picojson::value* typingVal = GetField(o, "typing");
		if (!group || !from || !typingVal || !typingVal->is<bool>())
		{
			++m_counters.dropJson;
			goto done_on_server_msg;
		}
		MemberState* m = (m_kind == GroupKind::None || *group != m_group) ? nullptr : FindMemberLocked(*from);
		if (!m || m->uid == m_you)
			goto done_on_server_msg;
		const bool isTyping = typingVal->get<bool>();
		const bool wasTyping = m->typingExpiresAt.has_value() && now < *m->typingExpiresAt;
		if (isTyping)
		{
			m->typingExpiresAt = now + kTypingPeerExpiry;
			if (!wasTyping)
				++m_serial;
		}
		else if (m->typingExpiresAt.has_value())
		{
			m->typingExpiresAt.reset();
			if (wasTyping)
				++m_serial;
		}
		goto done_on_server_msg;
	}

	if (*type == "chat-error")
	{
		const auto err = GetStr(o, "error", kMaxErrorBytes);
		const auto op = GetStr(o, "op", 32u);
		if (op && *op == "chat-typing")
		{
			// Ephemeral typing errors never surface as chat system lines.
		}
		else if (op && *op == "chat-rejoin")
		{
			if (m_rejoinSentAt)
				LeaveLocked();
		}
		else if (m_kind != GroupKind::None && err)
		{
			AddSystemLineLocked(CleanOr(*err, ChatText::kMaxMessageCodePoints, "Chat error."));
		}
		goto done_on_server_msg;
	}

	if (*type == "chat-reported")
	{
		const auto from = GetStr(o, "from", 36u);
		if (m_kind != GroupKind::None && from && IsValidUuid(*from))
			AddSystemLineLocked("Reported " + NameOfLocked(*from) + ".");
		goto done_on_server_msg;
	}

	++m_counters.dropJson;
	EmitDropLogLocked("unknown_chat_type", m_counters.dropJson, dropLog);

done_on_server_msg:;
	}
	if (!dropLog.empty())
		EmitLog(dropLog);
	return handled;
}

std::vector<std::string> ChatClient::TakeOutboxAt(Clock::time_point now)
{
	std::lock_guard lk(m_mtx);
	(void)TickPostSetGraceLocked(now);
	if ((now - m_hiddenChecked) >= kIgnorePollInterval)
	{
		m_hiddenChecked = now;
		RefreshHiddenLocked(false);
	}
	if (m_kind == GroupKind::Match && m_rejoinDue && m_streamReady)
	{
		QueueRejoinLocked(now);
	}
	else if (m_rejoinDue && m_streamReady)
	{
		m_rejoinDue = false;
		m_rejoinSentAt = now;
	}
	else if (m_rejoinSentAt && (now - *m_rejoinSentAt) > kRejoinTimeout)
	{
		LeaveLocked();
	}
	// Periodically re-publish our X25519 group key while server has not echoed it back
	// (prevents a single dropped chat-key POST from leaving peers stuck in dropMember forever).
	if (m_kind != GroupKind::None && m_key && m_streamReady && !m_rejoinDue && !m_rejoinSentAt)
	{
		const MemberState* me = FindMemberLocked(m_you);
		if (!me || !me->kx || *me->kx != m_key->publicKey)
			QueueKeyLocked(now);
	}
	ProcessPendingLocked(now);
	std::vector<std::string> out(
		std::make_move_iterator(m_outbox.begin()),
		std::make_move_iterator(m_outbox.end()));
	m_outbox.clear();
	return out;
}

std::vector<std::string> ChatClient::TakeOutbox()
{
	return TakeOutboxAt(Clock::now());
}

void ChatClient::ExpireKeyResendTimerForTest()
{
	std::lock_guard lk(m_mtx);
	if (m_keySentAt)
		*m_keySentAt = Clock::now() - kKeyResendInterval - std::chrono::seconds(1);
}

void ChatClient::ExpirePostSetGraceTimerForTest()
{
	std::lock_guard lk(m_mtx);
	if (m_postSetGraceExpiresAt)
		*m_postSetGraceExpiresAt = Clock::now() - std::chrono::seconds(1);
}

void ChatClient::ExpirePendingKeyWaitTimerForTest()
{
	std::lock_guard lk(m_mtx);
	const auto expiredAt = Clock::now() - kPendingKeyWaitTimeout - std::chrono::seconds(1);
	for (PendingMessage& pm : m_pending)
		pm.queuedAt = expiredAt;
}

size_t ChatClient::DispatchOutboxBatch(const std::vector<std::string>& batch,
                                       const std::function<bool(const std::string&)>& sendFn,
                                       bool& hadFailureOut)
{
	hadFailureOut = false;
	size_t sentCount = 0u;
	for (size_t i = 0u; i < batch.size(); ++i)
	{
		if (m_stopRequested.load(std::memory_order_acquire))
			break;
		if (sendFn(batch[i]))
		{
			++sentCount;
			std::lock_guard lk(m_mtx);
			m_outboxHeadFailCount = 0u;
			continue;
		}
		if (IsEphemeralTypingCommandJson(batch[i]))
		{
			// Drop ephemeral typing updates on transient failure rather than stalling real messages.
			continue;
		}
		hadFailureOut = true;
		std::string dropMsg;
		{
			std::lock_guard lk(m_mtx);
			// Only requeue while the current stream is still ready (disconnect resets via AwaitRejoinLocked).
			if (m_streamReady)
			{
				++m_outboxHeadFailCount;
				size_t requeueStart = i;
				if (m_outboxHeadFailCount >= kMaxOutboxHeadRetries)
				{
					m_outboxHeadFailCount = 0u;
					requeueStart = i + 1u;
					dropMsg = "[ForGlory:Chat] dropped outbound command after " +
						std::to_string(kMaxOutboxHeadRetries) + " failed POST retries";
				}
				for (size_t j = batch.size(); j > requeueStart; --j)
				{
					if (m_outbox.size() < kMaxOutbox)
						m_outbox.push_front(batch[j - 1u]);
				}
			}
		}
		if (!dropMsg.empty())
			EmitLog(dropMsg);
		break;
	}
	return sentCount;
}

size_t ChatClient::FlushOutboxWithSenderForTest(std::function<bool(const std::string&)> sender)
{
	const auto batch = TakeOutbox();
	bool hadFailure = false;
	return DispatchOutboxBatch(batch, sender, hadFailure);
}

void ChatClient::OnConnectionLost()
{
	const auto now = Clock::now();
	std::lock_guard lk(m_mtx);
	m_streamReady = false;
	WipeString(m_connToken);
	m_outbox.clear();
	m_outboxHeadFailCount = 0u;
	if (IsPostSetGraceExpiredLocked(now))
	{
		LeaveLocked();
		return;
	}
	if (m_kind != GroupKind::None)
		AwaitRejoinLocked();
}

bool ChatClient::HasActiveGroup() const
{
	const auto now = Clock::now();
	std::lock_guard lk(m_mtx);
	return m_kind != GroupKind::None && !IsPostSetGraceExpiredLocked(now);
}

bool ChatClient::HasActiveMatchGroup(std::string_view expectedGroupId) const
{
	const auto now = Clock::now();
	std::lock_guard lk(m_mtx);
	if (m_kind != GroupKind::Match || IsPostSetGraceExpiredLocked(now))
		return false;
	return expectedGroupId.empty() || m_group == expectedGroupId;
}

std::string ChatClient::ActiveGroupId() const
{
	const auto now = Clock::now();
	std::lock_guard lk(m_mtx);
	if (m_kind == GroupKind::None || IsPostSetGraceExpiredLocked(now))
		return {};
	return m_group;
}

bool ChatClient::BeginPostSetGrace(std::string_view matchId, std::chrono::seconds duration)
{
	if (matchId.empty() || duration.count() <= 0)
		return false;
	const auto now = Clock::now();
	std::lock_guard lk(m_mtx);
	if (m_kind != GroupKind::Match || m_group != matchId)
		return false;
	const auto deadline = now + duration;
	if (m_postSetGraceExpiresAt && m_postSetGraceGroup == m_group)
	{
		if (deadline < *m_postSetGraceExpiresAt)
			*m_postSetGraceExpiresAt = deadline;
		return now < *m_postSetGraceExpiresAt;
	}
	m_postSetGraceGroup = m_group;
	m_postSetGraceExpiresAt = deadline;
	return true;
}

bool ChatClient::IsPostSetGraceActive(std::string_view expectedMatchId) const
{
	const auto now = Clock::now();
	std::lock_guard lk(m_mtx);
	if (!m_postSetGraceExpiresAt || m_kind != GroupKind::Match || m_group != m_postSetGraceGroup)
		return false;
	if (now >= *m_postSetGraceExpiresAt)
		return false;
	return expectedMatchId.empty() || m_group == expectedMatchId;
}

bool ChatClient::TickPostSetGrace()
{
	const auto now = Clock::now();
	std::lock_guard lk(m_mtx);
	return TickPostSetGraceLocked(now);
}

ChatClient::SendResult ChatClient::Send(const std::string& text)
{
	auto cleaned = CleanBounded(text, ChatText::kMaxMessageCodePoints, CC::kMaxTextBytes);
	if (!cleaned)
		return SendResult::Empty;
	const auto now = Clock::now();
	std::lock_guard lk(m_mtx);
	(void)TickPostSetGraceLocked(now);
	if (m_kind == GroupKind::None || !m_identity)
		return SendResult::NoGroup;
	if (!AnyReaderLocked() && !HasOtherMemberAwaitingKeyLocked())
		return SendResult::NoReaders;
	while (!m_sentTimes.empty() && (now - m_sentTimes.front()) > std::chrono::minutes(1))
		m_sentTimes.pop_front();
	const size_t recent = static_cast<size_t>(std::count_if(m_sentTimes.begin(), m_sentTimes.end(),
		[&](Clock::time_point t) { return (now - t) < kSendBurstWindow; }));
	if (recent >= kSendBurst || m_sentTimes.size() >= kSendPerMinute || m_pending.size() >= kMaxPending)
		return SendResult::TooFast;

	m_sentTimes.push_back(now);
	m_pending.push_back(PendingMessage{ *cleaned, now });

	StoredLine l{};
	l.view.kind = 1u;
	l.view.uid = m_you;
	const MemberState* me = FindMemberLocked(m_you);
	l.view.sender = me ? me->name : std::string("You");
	l.view.text = std::move(*cleaned);
	l.view.color = ColorOfLocked(m_you);
	l.view.staffBadge = me ? me->staffBadge : std::string{};
	AddLineLocked(std::move(l));
	ClearLocalTypingLocked();
	PruneTypingOutboxLocked();
	ProcessPendingLocked(now);
	return SendResult::Sent;
}

void ChatClient::SetLocalTyping(bool active)
{
	SetLocalTypingAt(active, Clock::now());
}

void ChatClient::SetLocalTypingAtForTest(bool active, Clock::time_point now)
{
	SetLocalTypingAt(active, now);
}

void ChatClient::SetLocalTypingAt(bool active, Clock::time_point now)
{
	std::lock_guard lk(m_mtx);
	(void)TickPostSetGraceLocked(now);
	if (!m_serverSupportsTyping || m_kind == GroupKind::None || m_group.empty())
	{
		ClearLocalTypingLocked();
		return;
	}
	if (active)
	{
		const bool hasOtherMember = std::any_of(m_members.begin(), m_members.end(),
			[&](const MemberState& m) { return m.uid != m_you; });
		if (!hasOtherMember)
		{
			ClearLocalTypingLocked();
			return;
		}
		const bool sameGroup = (m_lastTypingSentGroup == m_group);
		if (m_localTypingActive && sameGroup && m_lastTypingSentAt &&
		    (now - *m_lastTypingSentAt) < kTypingHeartbeatInterval)
		{
			return;
		}
		picojson::object o;
		o["type"] = picojson::value("chat-typing");
		o["group"] = picojson::value(m_group);
		o["typing"] = picojson::value(true);
		QueueTypingOutboxLocked(picojson::value(o).serialize());
		m_localTypingActive = true;
		m_lastTypingSentAt = now;
		m_lastTypingSentGroup = m_group;
	}
	else if (m_localTypingActive)
	{
		const bool shouldSendStop = (m_lastTypingSentGroup == m_group);
		ClearLocalTypingLocked();
		if (shouldSendStop)
		{
			picojson::object o;
			o["type"] = picojson::value("chat-typing");
			o["group"] = picojson::value(m_group);
			o["typing"] = picojson::value(false);
			QueueTypingOutboxLocked(picojson::value(o).serialize());
		}
	}
}

void ChatClient::AddNotice(std::string_view text)
{
	auto cleaned = ChatText::Clean(text);
	if (!cleaned)
		return;
	std::lock_guard lk(m_mtx);
	AddSystemLineLocked(std::move(*cleaned));
}

void ChatClient::LeaveMatchGroup()
{
	std::lock_guard lk(m_mtx);
	LeaveMatchGroupLocked();
}

void ChatClient::SetHidden(const std::string& uid, bool hidden)
{
	if (!IsValidUuid(uid))
		return;
	std::lock_guard lk(m_mtx);
	RefreshHiddenLocked(true);
	if (hidden == m_hidden.contains(uid))
		return;
	if (hidden)
	{
		if (m_hidden.size() >= kMaxHidden)
			m_hidden.erase(m_hidden.begin());
		m_hidden.insert(uid);
	}
	else
	{
		m_hidden.erase(uid);
	}
	SaveHiddenLocked();
	++m_serial;
}

bool ChatClient::IsHidden(const std::string& uid)
{
	std::lock_guard lk(m_mtx);
	LoadHiddenLocked();
	return m_hidden.contains(uid);
}

void ChatClient::CheckIgnoreFile()
{
	std::lock_guard lk(m_mtx);
	RefreshHiddenLocked(false);
}

bool ChatClient::Report(const std::string& uid, const std::string& reason)
{
	std::lock_guard lk(m_mtx);
	if (m_kind == GroupKind::None || uid == m_you || !FindMemberLocked(uid))
		return false;

	picojson::array messages;
	size_t bytes = 0;
	for (auto it = m_lines.rbegin(); it != m_lines.rend() && messages.size() < kMaxReportedMessages; ++it)
	{
		if (it->view.kind != 0u || it->view.uid != uid)
			continue;
		picojson::object m;
		m["seq"] = picojson::value(static_cast<double>(it->seq));
		m["text"] = picojson::value(it->raw);
		m["sig"] = picojson::value(CC::ToHex(it->sig));
		const size_t entrySize = picojson::value(m).serialize().size() + 1u;
		if (bytes + entrySize > kMaxReportMessagesBytes)
			break;
		bytes += entrySize;
		messages.emplace_back(std::move(m));
	}
	if (messages.empty())
	{
		AddSystemLineLocked(NameOfLocked(uid) + " has sent nothing to report.");
		return false;
	}
	std::reverse(messages.begin(), messages.end());

	picojson::object o;
	o["type"] = picojson::value("chat-report");
	o["group"] = picojson::value(m_group);
	o["from"] = picojson::value(uid);
	std::string cleanReason = CleanBounded(reason, kMaxReasonBytes, kMaxReasonBytes).value_or(std::string{});
	o["reason"] = picojson::value(cleanReason);
	o["messages"] = picojson::value(messages);

	// Enforce exact serialized <= 8 KiB wire cap (accounting for JSON escaping in reason & messages):
	// drop oldest reported messages first so the newest signed messages always fit safely.
	std::string serialized = picojson::value(o).serialize();
	while (serialized.size() > kMaxPacketBytes && messages.size() > 1u)
	{
		messages.erase(messages.begin());
		o["messages"] = picojson::value(messages);
		serialized = picojson::value(o).serialize();
	}
	while (serialized.size() > kMaxPacketBytes && !cleanReason.empty())
	{
		cleanReason = std::string(ChatText::Truncate(cleanReason, cleanReason.size() / 2u, cleanReason.size() / 2u));
		o["reason"] = picojson::value(cleanReason);
		serialized = picojson::value(o).serialize();
	}
	if (serialized.size() > kMaxPacketBytes)
		return false;

	QueueOutboxLocked(serialized);
	++m_counters.reports;
	return true;
}

BrawlOnlineCore::ChatViewSnapshot ChatClient::GetView(uint64_t knownSerial, bool& changedOut)
{
	return GetViewAt(knownSerial, changedOut, Clock::now());
}

BrawlOnlineCore::ChatViewSnapshot ChatClient::GetViewAtForTest(uint64_t knownSerial, bool& changedOut, Clock::time_point now)
{
	return GetViewAt(knownSerial, changedOut, now);
}

BrawlOnlineCore::ChatViewSnapshot ChatClient::GetViewAt(uint64_t knownSerial, bool& changedOut, Clock::time_point now)
{
	std::lock_guard lk(m_mtx);
	(void)TickPostSetGraceLocked(now);
	LoadHiddenLocked();
	bool typingExpired = false;
	for (MemberState& m : m_members)
	{
		if (m.typingExpiresAt && now >= *m.typingExpiresAt)
		{
			m.typingExpiresAt.reset();
			typingExpired = true;
		}
	}
	if (typingExpired)
		++m_serial;
	changedOut = (m_serial != knownSerial);
	BrawlOnlineCore::ChatViewSnapshot snap{};
	snap.active = (m_kind != GroupKind::None);
	snap.isRoom = (m_kind == GroupKind::Room);
	snap.serial = m_serial;
	snap.groupNumber = (m_kind == GroupKind::None) ? 0u : m_counters.groups;
	snap.lastMessageMs = m_lastMessageMs;
	snap.code = CodeLocked();
	snap.title = TitleLocked();
	snap.members.reserve(m_members.size());
	for (size_t i = 0; i < m_members.size(); ++i)
	{
		const MemberState& m = m_members[i];
		BrawlOnlineCore::ChatMemberView cm{};
		cm.uid = m.uid;
		cm.name = m.name;
		cm.code = m.code;
		cm.isMe = (m.uid == m_you);
		cm.hasKey = m.kx.has_value();
		cm.hidden = m_hidden.contains(m.uid);
		cm.typing = m.typingExpiresAt.has_value() && now < *m.typingExpiresAt;
		cm.color = static_cast<int>(i % kChatColorSlots);
		cm.staffBadge = m.staffBadge;
		snap.members.push_back(std::move(cm));
	}
	snap.recentLines.reserve(m_lines.size());
	for (const StoredLine& l : m_lines)
		snap.recentLines.push_back(l.view);
	return snap;
}

ChatClient::Counters ChatClient::GetCounters() const
{
	std::lock_guard lk(m_mtx);
	return m_counters;
}

std::string ChatClient::GetConnTokenForTest() const
{
	std::lock_guard lk(m_mtx);
	return m_connToken;
}

void ChatClient::StartTransportLocked()
{
	m_stopRequested.store(false, std::memory_order_release);
	m_streamThread = std::thread([this]() { StreamThreadMain(); });
	m_outboxThread = std::thread([this]() { OutboxThreadMain(); });
}

void ChatClient::StopTransport()
{
	m_stopRequested.store(true, std::memory_order_release);
	m_outboxCv.notify_all();
	m_streamCv.notify_all();
#ifdef _WIN32
	{
		std::lock_guard hlk(m_handleMtx);
		if (m_activeRequest)
		{
			::WinHttpCloseHandle(static_cast<HINTERNET>(m_activeRequest));
			m_activeRequest = nullptr;
		}
		if (m_activeConnect)
		{
			::WinHttpCloseHandle(static_cast<HINTERNET>(m_activeConnect));
			m_activeConnect = nullptr;
		}
		if (m_activeSession)
		{
			::WinHttpCloseHandle(static_cast<HINTERNET>(m_activeSession));
			m_activeSession = nullptr;
		}
		if (m_outboxActiveRequest)
		{
			::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveRequest));
			m_outboxActiveRequest = nullptr;
		}
		if (m_outboxActiveConnect)
		{
			::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveConnect));
			m_outboxActiveConnect = nullptr;
		}
		if (m_outboxActiveSession)
		{
			::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveSession));
			m_outboxActiveSession = nullptr;
		}
		m_outboxConnBaseUrl.clear();
		m_outboxConnUa.clear();
	}
#endif
	if (m_streamThread.joinable())
		m_streamThread.join();
	if (m_outboxThread.joinable())
		m_outboxThread.join();
	CloseOutboxSessionHandles();
}

void ChatClient::CloseOutboxSessionHandles()
{
#ifdef _WIN32
	std::lock_guard hlk(m_handleMtx);
	if (m_outboxActiveRequest)
	{
		::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveRequest));
		m_outboxActiveRequest = nullptr;
	}
	if (m_outboxActiveConnect)
	{
		::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveConnect));
		m_outboxActiveConnect = nullptr;
	}
	if (m_outboxActiveSession)
	{
		::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveSession));
		m_outboxActiveSession = nullptr;
	}
	m_outboxConnBaseUrl.clear();
	m_outboxConnUa.clear();
#endif
}

#ifdef _WIN32
namespace
{
	std::wstring BuildChatHttpUserAgentWide(std::string_view configuredVersion)
	{
		std::string raw(configuredVersion);
		if (raw.empty())
		{
			if (const char* envVer = std::getenv("FORGLORY_CLIENT_VERSION"); envVer && envVer[0] != '\0')
				raw = envVer;
			else if (const char* launcherVer = std::getenv("FORGLORY_LAUNCHER_VERSION"); launcherVer && launcherVer[0] != '\0')
			{
				raw = launcherVer;
				if (raw.find('-') == std::string::npos)
					raw += "-cemu-poyo";
			}
		}
		std::wstring ua = L"4Glory/";
		size_t appended = 0u;
		for (unsigned char c : raw)
		{
			if (appended >= 64u)
				break;
			if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
			    c == '.' || c == '-' || c == '_' || c == '+')
			{
				ua.push_back(static_cast<wchar_t>(c));
				++appended;
			}
		}
		if (appended == 0u)
			ua += L"0.3.17-cemu-poyo";
		return ua;
	}
} // namespace
#endif

bool ChatClient::PostChatCommandSync(const std::string& baseUrl, const std::string& connToken, const std::string& bodyJson)
{
#ifdef _WIN32
	if (m_stopRequested.load(std::memory_order_acquire))
		return false;
	if (baseUrl.empty() || !IsValidConnToken(connToken) || bodyJson.empty() || bodyJson.size() > kMaxPacketBytes)
		return false;
	const auto parsed = CrackAllowedUrl(baseUrl + "/v1/chat/send");
	if (!parsed)
		return false;

	std::string clientVer;
	{
		std::lock_guard lk(m_mtx);
		clientVer = m_appVersion;
	}
	const std::wstring ua = BuildChatHttpUserAgentWide(clientVer);

	// Reuse a persistent WinHTTP session + connection per (baseUrl, UA) with HTTP/2 enabled so
	// chat-key and chat-send POSTs complete in 1 RTT instead of paying a cold TLS handshake per POST.
	bool needOpen = false;
	{
		std::lock_guard hlk(m_handleMtx);
		if (m_stopRequested.load(std::memory_order_acquire))
			return false;
		needOpen = (!m_outboxActiveSession || !m_outboxActiveConnect ||
		            m_outboxConnBaseUrl != baseUrl || m_outboxConnUa != ua);
	}
	if (needOpen)
	{
		CloseOutboxSessionHandles();
		HINTERNET hSession = ::WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
			WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		if (!hSession)
			return false;
		HardenWinHttpHandles(hSession, nullptr, parsed->isHttps);
#ifndef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
		constexpr DWORD kWinHttpOptEnableHttpProtocol = 133u;
#else
		constexpr DWORD kWinHttpOptEnableHttpProtocol = WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL;
#endif
#ifndef WINHTTP_PROTOCOL_FLAG_HTTP2
		constexpr DWORD kWinHttpProtoHttp2 = 0x1u;
#else
		constexpr DWORD kWinHttpProtoHttp2 = WINHTTP_PROTOCOL_FLAG_HTTP2;
#endif
		DWORD http2Flags = kWinHttpProtoHttp2;
		(void)::WinHttpSetOption(hSession, kWinHttpOptEnableHttpProtocol, &http2Flags, sizeof(http2Flags));
		HINTERNET hConnect = ::WinHttpConnect(hSession, parsed->host.c_str(), parsed->port, 0);
		if (!hConnect)
		{
			::WinHttpCloseHandle(hSession);
			return false;
		}
		std::lock_guard hlk(m_handleMtx);
		if (m_stopRequested.load(std::memory_order_acquire))
		{
			::WinHttpCloseHandle(hConnect);
			::WinHttpCloseHandle(hSession);
			return false;
		}
		m_outboxActiveSession = hSession;
		m_outboxActiveConnect = hConnect;
		m_outboxConnBaseUrl = baseUrl;
		m_outboxConnUa = ua;
	}

	const DWORD reqFlags = parsed->isHttps ? WINHTTP_FLAG_SECURE : 0u;
	HINTERNET hReq = nullptr;
	{
		std::lock_guard hlk(m_handleMtx);
		if (m_stopRequested.load(std::memory_order_acquire) || !m_outboxActiveConnect)
			return false;
		hReq = ::WinHttpOpenRequest(static_cast<HINTERNET>(m_outboxActiveConnect), L"POST",
			parsed->target.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
		if (!hReq)
		{
			if (m_outboxActiveConnect)
			{
				::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveConnect));
				m_outboxActiveConnect = nullptr;
			}
			if (m_outboxActiveSession)
			{
				::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveSession));
				m_outboxActiveSession = nullptr;
			}
			m_outboxConnBaseUrl.clear();
			m_outboxConnUa.clear();
			return false;
		}
		m_outboxActiveRequest = hReq;
	}

	HardenWinHttpHandles(nullptr, hReq, parsed->isHttps);
	(void)::WinHttpSetTimeouts(hReq, 3000, 3000, 5000, 5000);
	std::wstring hdrs = Utf8ToWide(
		"Content-Type: application/json\r\n"
		"Accept: application/json\r\n"
		"X-Chat-Conn-Token: " + connToken + "\r\n");
	(void)::WinHttpAddRequestHeaders(hReq, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
		WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
	if (!hdrs.empty())
		CC::Wipe(hdrs.data(), hdrs.size() * sizeof(wchar_t));
	hdrs.clear();

	bool ok = false;
	DWORD statusCode = 0;
	DWORD winErr = 0;
	if (::WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
		const_cast<char*>(bodyJson.data()), static_cast<DWORD>(bodyJson.size()),
		static_cast<DWORD>(bodyJson.size()), 0) &&
		::WinHttpReceiveResponse(hReq, nullptr))
	{
		DWORD sz = sizeof(statusCode);
		if (::WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
			WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &sz, WINHTTP_NO_HEADER_INDEX))
		{
			ok = (statusCode >= 200 && statusCode < 300);
		}
		else
		{
			winErr = ::GetLastError();
		}
		// Drain the small JSON response body so WinHTTP keeps the HTTP/1.1 Keep-Alive / HTTP/2 socket pooled.
		char drainBuf[512];
		size_t drained = 0u;
		while (drained < 4096u)
		{
			DWORD avail = 0;
			if (!::WinHttpQueryDataAvailable(hReq, &avail) || avail == 0u)
				break;
			const DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(drainBuf)));
			DWORD got = 0;
			if (!::WinHttpReadData(hReq, drainBuf, toRead, &got) || got == 0u)
				break;
			drained += got;
		}
	}
	else
	{
		winErr = ::GetLastError();
	}
	{
		std::lock_guard hlk(m_handleMtx);
		if (m_outboxActiveRequest)
		{
			::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveRequest));
			m_outboxActiveRequest = nullptr;
		}
		// Reset persistent session/connect on any error so the next attempt opens cleanly.
		if (!ok)
		{
			if (m_outboxActiveConnect)
			{
				::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveConnect));
				m_outboxActiveConnect = nullptr;
			}
			if (m_outboxActiveSession)
			{
				::WinHttpCloseHandle(static_cast<HINTERNET>(m_outboxActiveSession));
				m_outboxActiveSession = nullptr;
			}
			m_outboxConnBaseUrl.clear();
			m_outboxConnUa.clear();
		}
	}
	if (!ok && !m_stopRequested.load(std::memory_order_acquire))
	{
		EmitLog("[ForGlory:Chat] POST /v1/chat/send failed (http=" + std::to_string(statusCode) +
			", winErr=" + std::to_string(winErr) + ")");
	}
	return ok;
#else
	(void)baseUrl;
	(void)connToken;
	(void)bodyJson;
	return false;
#endif
}

void ChatClient::OutboxThreadMain()
{
	while (!m_stopRequested.load(std::memory_order_acquire))
	{
		std::vector<std::string> batch;
		std::string baseUrl;
		std::string token;
		{
			std::unique_lock lk(m_mtx);
			m_outboxCv.wait_for(lk, std::chrono::milliseconds(250), [&]() {
				if (m_stopRequested.load(std::memory_order_acquire))
					return true;
				if (!m_streamReady || m_connToken.empty())
					return false;
				const bool pendingActionable =
					!m_pending.empty() && (AnyReaderLocked() || !HasOtherMemberAwaitingKeyLocked());
				return !m_outbox.empty() || pendingActionable || m_rejoinDue;
			});
			if (m_stopRequested.load(std::memory_order_acquire))
				break;
			if (!m_streamReady || m_connToken.empty())
			{
				(void)TickPostSetGraceLocked(Clock::now());
				continue;
			}
			baseUrl = m_baseUrl;
			token = m_connToken;
		}

		batch = TakeOutbox();
		bool hadFailure = false;
		if (!batch.empty())
		{
			(void)DispatchOutboxBatch(
				batch,
				[&](const std::string& msg) { return PostChatCommandSync(baseUrl, token, msg); },
				hadFailure);
		}
		WipeString(token);
		if (hadFailure && !m_stopRequested.load(std::memory_order_acquire))
		{
			std::unique_lock lk(m_mtx);
			m_outboxCv.wait_for(lk, std::chrono::milliseconds(500), [&]() {
				return m_stopRequested.load(std::memory_order_acquire);
			});
		}
	}
	CloseOutboxSessionHandles();
}

void ChatClient::StreamThreadMain()
{
#ifdef _WIN32
	int backoffMs = 1000;
	while (!m_stopRequested.load(std::memory_order_acquire))
	{
		std::string baseUrl;
		std::string clientVer;
		std::string helloJson;
		ScopedStringWiper helloWiper{ helloJson };
		{
			std::lock_guard lk(m_mtx);
			baseUrl = m_baseUrl;
			clientVer = m_appVersion;
		}
		helloJson = BuildHelloJson();
		const auto parsed = CrackAllowedUrl(baseUrl + "/v1/chat/stream");
		if (!parsed || helloJson.empty() || helloJson.size() > kMaxPacketBytes)
		{
			EmitLog(std::string("[ForGlory:Chat] stream aborted before connect (urlOk=") +
				(parsed ? "1" : "0") + ", helloBytes=" + std::to_string(helloJson.size()) + ")");
			break;
		}

		const std::wstring ua = BuildChatHttpUserAgentWide(clientVer);
		HINTERNET hSession = ::WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
			WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		HINTERNET hConnect = hSession ? ::WinHttpConnect(hSession, parsed->host.c_str(), parsed->port, 0) : nullptr;
		const DWORD reqFlags = parsed->isHttps ? WINHTTP_FLAG_SECURE : 0u;
		HINTERNET hReq = hConnect
			? ::WinHttpOpenRequest(hConnect, L"POST", parsed->target.c_str(),
				nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags)
			: nullptr;
		{
			std::lock_guard hlk(m_handleMtx);
			if (m_stopRequested.load(std::memory_order_acquire))
			{
				if (hReq) ::WinHttpCloseHandle(hReq);
				if (hConnect) ::WinHttpCloseHandle(hConnect);
				if (hSession) ::WinHttpCloseHandle(hSession);
				break;
			}
			m_activeSession = hSession;
			m_activeConnect = hConnect;
			m_activeRequest = hReq;
		}

		bool connectedOk = false;
		bool authDenied = false;
		DWORD streamStatus = 0;
		DWORD streamErr = 0;
		if (hReq)
		{
			HardenWinHttpHandles(hSession, hReq, parsed->isHttps);
			// 3s resolve/connect, 5s send, 45s receive timeout (3x mm's 15s ping keepalive)
			// so transient jitter never churns idle streams while dead links recover cleanly
			// and StopTransport() wakes blocked reads immediately by closing hReq.
			(void)::WinHttpSetTimeouts(hReq, 3000, 3000, 5000, 45000);
			const std::wstring hdrs = L"Content-Type: application/json\r\nAccept: application/x-ndjson\r\n";
			(void)::WinHttpAddRequestHeaders(hReq, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
				WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

			const BOOL sent = ::WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
				const_cast<char*>(helloJson.data()), static_cast<DWORD>(helloJson.size()),
				static_cast<DWORD>(helloJson.size()), 0);
			// Wipe playKey from stack memory immediately once WinHttpSendRequest finishes.
			WipeString(helloJson);
			if (sent && ::WinHttpReceiveResponse(hReq, nullptr))
			{
				DWORD statusCode = 0;
				DWORD sz = sizeof(statusCode);
				if (::WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
					WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &sz, WINHTTP_NO_HEADER_INDEX))
				{
					streamStatus = statusCode;
					if (statusCode == 401u || statusCode == 403u)
					{
						authDenied = true;
					}
					else if (statusCode == 200u)
					{
						connectedOk = true;
						backoffMs = 1000;
						std::string lineBuf;
						lineBuf.reserve(1024u);
						ScopedStringWiper lineWiper{ lineBuf };
						bool lineOversized = false;
						char chunk[2048]{};
						while (!m_stopRequested.load(std::memory_order_acquire))
						{
							// Query available chunked bytes before WinHttpReadData so synchronous
							// WinHTTP delivers sub-2KiB NDJSON frames immediately without blocking
							// to fill the 2048-byte buffer.
							DWORD avail = 0u;
							if (!::WinHttpQueryDataAvailable(hReq, &avail))
							{
								streamErr = ::GetLastError();
								break;
							}
							if (avail == 0u)
								break;
							if (m_stopRequested.load(std::memory_order_acquire))
								break;
							const DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(chunk)));
							DWORD got = 0u;
							if (!::WinHttpReadData(hReq, chunk, toRead, &got))
							{
								streamErr = ::GetLastError();
								break;
							}
							if (got == 0u)
								break;
							for (DWORD i = 0; i < got; ++i)
							{
								const char c = chunk[i];
								if (c == '\n')
								{
									if (!lineOversized)
									{
										if (!lineBuf.empty() && lineBuf.back() == '\r')
											lineBuf.pop_back();
										if (!lineBuf.empty())
											(void)OnServerMessage(lineBuf);
									}
									WipeString(lineBuf);
									lineOversized = false;
								}
								else if (!lineOversized)
								{
									if (lineBuf.size() < kMaxPacketBytes)
										lineBuf.push_back(c);
									else
										lineOversized = true;
								}
							}
						}
						CC::Wipe(chunk, sizeof(chunk));
					}
				}
				else
				{
					streamErr = ::GetLastError();
				}
			}
			else
			{
				streamErr = ::GetLastError();
			}
		}
		else
		{
			streamErr = ::GetLastError();
		}

		{
			std::lock_guard hlk(m_handleMtx);
			if (m_activeRequest)
			{
				::WinHttpCloseHandle(static_cast<HINTERNET>(m_activeRequest));
				m_activeRequest = nullptr;
			}
			if (m_activeConnect)
			{
				::WinHttpCloseHandle(static_cast<HINTERNET>(m_activeConnect));
				m_activeConnect = nullptr;
			}
			if (m_activeSession)
			{
				::WinHttpCloseHandle(static_cast<HINTERNET>(m_activeSession));
				m_activeSession = nullptr;
			}
		}

		if (!connectedOk && !m_stopRequested.load(std::memory_order_acquire))
		{
			EmitLog("[ForGlory:Chat] stream connect failed (http=" + std::to_string(streamStatus) +
				", winErr=" + std::to_string(streamErr) +
				", authDenied=" + (authDenied ? "1" : "0") + ")");
		}
		if (m_stopRequested.load(std::memory_order_acquire) || authDenied)
			break;
		if (connectedOk)
		{
			EmitLog("[ForGlory:Chat] stream disconnected (winErr=" + std::to_string(streamErr) + "); reconnecting");
			OnConnectionLost();
		}

		std::unique_lock slk(m_mtx);
		m_streamCv.wait_for(slk, std::chrono::milliseconds(backoffMs), [&]() {
			return m_stopRequested.load(std::memory_order_acquire);
		});
		backoffMs = std::min(backoffMs * 2, 15000);
	}
#endif
}

ChatClient& GlobalChatClient()
{
	static ChatClient instance;
	return instance;
}
} // namespace ForGloryOnline
