// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// BrawlOnline-parity invisible E2EE chat engine and WinHTTP NDJSON transport client.
//
// Wire contract:
//   - Stream:  POST {base}/v1/chat/stream  (JSON `hello` with Ed25519 `chatKey`, response NDJSON)
//   - Send:    POST {base}/v1/chat/send    (header `X-Chat-Conn-Token`, JSON `chat-*` commands)
//   - Crypto:  Monocypher 4 (Ed25519 identity & message/kx signatures, X25519 group keys,
//              BLAKE2b-256 pair keys, XChaCha20-Poly1305 pairwise AEAD boxes)
//   - Storage: <onlineDir>/chat-identity.key (64 hex seed, exclusive create, shared with launcher)
//              <onlineDir>/chat-hidden.json  ({"hidden":[...]}, atomic write, shared with launcher)
//
// All public methods are thread-safe. Crypto and HTTP run off the CPU/GPU thread.

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/ForGlory/ForGloryChatCrypto.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace ForGloryOnline
{
	class ChatClient
	{
	public:
		using Clock = std::chrono::steady_clock;

		enum class SendResult : uint8_t
		{
			Sent = 0,
			Empty,
			NoGroup,
			NoReaders,
			TooFast,
		};

		struct Counters
		{
			uint64_t received = 0;
			uint64_t accepted = 0;
			uint64_t sent = 0;
			uint64_t groups = 0;
			uint64_t reports = 0;
			uint64_t dropJson = 0;
			uint64_t dropMember = 0;
			uint64_t dropBox = 0;
			uint64_t dropPlaintext = 0;
			uint64_t dropReplay = 0;
			uint64_t dropSignature = 0;
			uint64_t dropText = 0;
			uint64_t dropRate = 0;
			uint64_t badKeys = 0;
			uint64_t badGroups = 0;
		};

		using LogCallback = std::function<void(const std::string&)>;

		ChatClient() = default;
		~ChatClient();

		ChatClient(const ChatClient&) = delete;
		ChatClient& operator=(const ChatClient&) = delete;

		// Optional zero-PII diagnostic log callback (invoked outside m_mtx).
		void SetLogCallback(LogCallback cb);

		// Configure local identity, storage directory, and HTTPS/loopback chat API base URL.
		// Starts background NDJSON stream + outbox sender when startTransport is true and credentials are valid.
		void Configure(const std::filesystem::path& onlineDir,
		               std::string uid,
		               std::string playKey,
		               std::string baseUrl,
		               std::string appVersion = kDefaultClientVersion,
		               bool startTransport = true);

		// Stop background transport threads cleanly and wipe sensitive in-memory group keys.
		void Shutdown();

		// Persistent Ed25519 install identity public key (64 lowercase hex digits).
		// Creates <onlineDir>/chat-identity.key exclusively if missing. Empty on I/O failure.
		std::string IdentityPublicKeyHex();

		// Builds the JSON `hello` payload sent to POST /v1/chat/stream.
		std::string BuildHelloJson();

		// Process one server JSON line (chat-hello-ok, chat-group, chat-msg, chat-reported, chat-error, ping).
		// Returns true if the packet was recognized as a chat protocol message.
		bool OnServerMessage(const std::string& packet);

		// Drain outbound JSON commands (chat-key, chat-send, chat-leave, chat-rejoin, chat-report).
		std::vector<std::string> TakeOutbox();

		// Notify that the stream disconnected; retains group history and queues chat-rejoin on reconnect.
		void OnConnectionLost();

		// True when currently inside an active server chat-group (room or match).
		bool HasActiveGroup() const;

		// True when currently inside an active server match chat-group (and, when expectedGroupId
		// is non-empty, strictly matching that match/group ID) whose post-set grace has not elapsed.
		bool HasActiveMatchGroup(std::string_view expectedGroupId = {}) const;

		// Active server chat group ID (empty when not in a group or post-set grace elapsed).
		std::string ActiveGroupId() const;

		// Arm a bounded post-set grace window on the active match chat group keyed strictly to
		// `matchId`. Idempotent for the same matchId (never extends an earlier deadline).
		bool BeginPostSetGrace(std::string_view matchId,
		                       std::chrono::seconds duration = std::chrono::seconds(60));

		// True while a post-set grace window is active for the current match group.
		bool IsPostSetGraceActive(std::string_view expectedMatchId = {}) const;

		// Check whether an armed post-set grace window has elapsed; if so, queue `chat-leave`
		// and tear down the match group immediately. Returns true if an armed grace just expired.
		bool TickPostSetGrace();

		// Send a message to the current E2EE chat group.
		SendResult Send(const std::string& text);

		// Notify the active chat group that the local player is actively typing (throttled ~1.5s,
		// edge-triggered stop on false, zero DB persistence).
		void SetLocalTyping(bool active);

		// Append a local grey system notice (never sent over the wire).
		void AddNotice(std::string_view text);

		// Leave the active match chat group (sends `chat-leave`). Ignored for room groups.
		void LeaveMatchGroup();

		// Ignore list backed by <onlineDir>/chat-hidden.json (shared atomically with launcher).
		void SetHidden(const std::string& uid, bool hidden);
		bool IsHidden(const std::string& uid);
		void CheckIgnoreFile();

		// Emit an Ed25519-verifiable `chat-report` for recent messages received from `uid`.
		bool Report(const std::string& uid, const std::string& reason = {});

		// Snapshot for ForGloryOnlineChatUi; sets changedOut=false when serial matches knownSerial.
		BrawlOnlineCore::ChatViewSnapshot GetView(uint64_t knownSerial, bool& changedOut);

		// Diagnostic counters (unit tests & telemetry).
		Counters GetCounters() const;
		std::string GetConnTokenForTest() const;

		// Deterministic test reset (stops transport, wipes state, sets onlineDir & uid without starting threads).
		void ResetForTesting(const std::filesystem::path& onlineDir, const std::string& localUid);
		// Deterministic test hooks for transient HTTP failure requeue, unacked chat-key retry, pending-key wait, & typing timers.
		size_t FlushOutboxWithSenderForTest(std::function<bool(const std::string&)> sender);
		void ExpireKeyResendTimerForTest();
		void ExpirePostSetGraceTimerForTest();
		void ExpirePendingKeyWaitTimerForTest();
		void SetLocalTypingAtForTest(bool active, Clock::time_point now);
		bool OnServerMessageAtForTest(const std::string& packet, Clock::time_point now);
		BrawlOnlineCore::ChatViewSnapshot GetViewAtForTest(uint64_t knownSerial, bool& changedOut, Clock::time_point now);

	private:
		enum class GroupKind : uint8_t
		{
			None = 0,
			Room,
			Match,
		};

		struct MemberState
		{
			std::string uid;
			std::string name;
			std::string code;
			std::string staffBadge;
			ChatCrypto::Key32 idKey{};
			std::optional<ChatCrypto::Key32> kx;
			std::optional<ChatCrypto::Key32> pair;
			uint64_t lastSeq = 0;
			std::vector<std::pair<ChatCrypto::Key32, uint64_t>> pastKeys;
			double tokens = 8.0;
			Clock::time_point refilled{};
			std::optional<Clock::time_point> typingExpiresAt;
		};

		struct StoredLine
		{
			BrawlOnlineCore::ChatMessageView view{};
			uint64_t seq = 0;
			ChatCrypto::Sig64 sig{};
			std::string raw;
		};

		struct PendingMessage
		{
			std::string text;
			Clock::time_point queuedAt{};
		};

		struct FileStamp
		{
			bool exists = false;
			std::filesystem::file_time_type mtime{};
			uintmax_t size = 0;
			bool operator==(const FileStamp&) const = default;
		};

		void StartTransportLocked();
		void StopTransport();
		void CloseOutboxSessionHandles();
		void StreamThreadMain();
		void OutboxThreadMain();
		bool PostChatCommandSync(const std::string& baseUrl, const std::string& connToken, const std::string& bodyJson);
		std::vector<std::string> TakeOutboxAt(Clock::time_point now);
		size_t DispatchOutboxBatch(const std::vector<std::string>& batch,
		                           const std::function<bool(const std::string&)>& sendFn,
		                           bool& hadFailureOut);
		void EmitLog(const std::string& msg) const;
		void EmitDropLogLocked(const char* reason, uint64_t count, std::string& pendingLogOut);

		void LoadIdentityLocked();
		void RefreshHiddenLocked(bool always);
		void LoadHiddenLocked();
		void SaveHiddenLocked();
		void WipeKeysLocked();
		void LeaveLocked();
		void LeaveMatchGroupLocked();
		bool IsPostSetGraceExpiredLocked(Clock::time_point now) const noexcept;
		bool TickPostSetGraceLocked(Clock::time_point now);
		void AwaitRejoinLocked();
		void AddLineLocked(StoredLine line);
		void AddSystemLineLocked(std::string text);
		void QueueOutboxLocked(const std::string& json);
		void QueueTypingOutboxLocked(const std::string& json);
		void PruneTypingOutboxLocked();
		void ClearLocalTypingLocked();
		bool OnServerMessageAt(const std::string& packet, Clock::time_point now);
		void SetLocalTypingAt(bool active, Clock::time_point now);
		BrawlOnlineCore::ChatViewSnapshot GetViewAt(uint64_t knownSerial, bool& changedOut, Clock::time_point now);
		void QueueKeyLocked(Clock::time_point now);
		void QueueRejoinLocked(Clock::time_point now);
		void ProcessPendingLocked(Clock::time_point now);
		MemberState* FindMemberLocked(std::string_view uid);
		const MemberState* FindMemberLocked(std::string_view uid) const;
		int ColorOfLocked(std::string_view uid) const;
		bool AnyReaderLocked() const;
		bool HasOtherMemberAwaitingKeyLocked() const;
		std::string CodeLocked() const;
		std::string TitleLocked() const;
		std::string NameOfLocked(std::string_view uid) const;

		mutable std::mutex m_mtx;
		std::filesystem::path m_onlineDir;
		std::string m_localUid;
		std::string m_playKey;
		std::string m_baseUrl;
		std::string m_appVersion = "0.3.15-cemu-poyo";
		std::string m_connToken;
		bool m_streamReady = false;
		bool m_serverSupportsTyping = false;

		bool m_localTypingActive = false;
		std::optional<Clock::time_point> m_lastTypingSentAt;
		std::string m_lastTypingSentGroup;

		std::unique_ptr<ChatCrypto::Identity> m_identity;
		std::string m_identityHex;

		GroupKind m_kind = GroupKind::None;
		std::string m_group;
		std::string m_you;
		std::vector<MemberState> m_members;
		std::optional<ChatCrypto::GroupKey> m_key;
		std::optional<Clock::time_point> m_keySentAt;
		uint64_t m_seq = 0;

		std::deque<PendingMessage> m_pending;
		std::deque<std::string> m_outbox;
		uint32_t m_outboxHeadFailCount = 0u;
		std::deque<Clock::time_point> m_sentTimes;
		LogCallback m_logCb;
		Clock::time_point m_lastDropLogAt{};

		std::deque<StoredLine> m_lines;
		uint64_t m_nextLineId = 1;
		uint64_t m_serial = 1;
		uint64_t m_lastMessageMs = 0;

		bool m_rejoinDue = false;
		std::optional<Clock::time_point> m_rejoinSentAt;
		std::string m_postSetGraceGroup;
		std::optional<Clock::time_point> m_postSetGraceExpiresAt;

		bool m_hiddenLoaded = false;
		std::set<std::string> m_hidden;
		FileStamp m_hiddenStamp{};
		Clock::time_point m_hiddenChecked{};

		Counters m_counters{};

		// Transport worker state
		std::atomic<bool> m_stopRequested{ false };
		std::condition_variable m_outboxCv;
		std::condition_variable m_streamCv;
		std::thread m_streamThread;
		std::thread m_outboxThread;
		std::mutex m_handleMtx;
		void* m_activeSession = nullptr;
		void* m_activeConnect = nullptr;
		void* m_activeRequest = nullptr;
		void* m_outboxActiveSession = nullptr;
		void* m_outboxActiveConnect = nullptr;
		void* m_outboxActiveRequest = nullptr;
		std::string m_outboxConnBaseUrl;
		std::wstring m_outboxConnUa;
	};

	ChatClient& GlobalChatClient();
} // namespace ForGloryOnline
