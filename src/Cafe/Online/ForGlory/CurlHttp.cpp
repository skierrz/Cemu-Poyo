// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/ForGlory/CurlHttp.h"
#include "Cafe/Online/ForGlory/ForGloryChatCrypto.h"

#include <smash4_online/host.h>
#include <smash4_online/platform_util.h>

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>

namespace ForGloryOnline::CurlHttp
{
namespace
{
	using Clock = std::chrono::steady_clock;

	constexpr int kAbortPollMs = 50;
	constexpr int kMaxPollMs = 1000;
	constexpr size_t kMaxEtagBytes = 255u;

	struct EasyDeleter
	{
		void operator()(CURL* h) const noexcept { ::curl_easy_cleanup(h); }
	};
	struct UrlDeleter
	{
		void operator()(CURLU* h) const noexcept { ::curl_url_cleanup(h); }
	};

	bool EqualsNoCase(std::string_view a, std::string_view b) noexcept
	{
		return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
			return std::tolower(x) == std::tolower(y);
		});
	}

	bool IsReadableNonEmptyFile(const std::string& candidate)
	{
		if (candidate.empty())
			return false;
		// peek() also rules out directories and empty files, which open fine.
		return std::ifstream(candidate, std::ios::binary).peek() != std::ifstream::traits_type::eof();
	}

	// Probe standard system CA bundle locations across Linux distros and macOS.
	const std::string& SystemCaBundlePath()
	{
		static const std::string path = []() -> std::string {
			const char* const candidates[] = {
				"/etc/ssl/certs/ca-certificates.crt",
				"/etc/pki/tls/certs/ca-bundle.crt",
				"/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
				"/etc/ssl/ca-bundle.pem",
				"/etc/ssl/cert.pem",
			};
			for (const char* candidate : candidates)
			{
				if (candidate && IsReadableNonEmptyFile(candidate))
					return candidate;
			}
			return {};
		}();
		return path;
	}

	void ConfigureTlsRoots(CURL* easy, CURLcode& setup)
	{
		if (setup != CURLE_OK)
			return;
		if (const auto envCa = smash4_online::platform::get_env("SSL_CERT_FILE");
		    envCa && IsReadableNonEmptyFile(*envCa))
		{
			setup = ::curl_easy_setopt(easy, CURLOPT_CAINFO, envCa->c_str());
			return;
		}
#if defined(_WIN32)
		setup = ::curl_easy_setopt(easy, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_NATIVE_CA));
#else
		if (const std::string& ca = SystemCaBundlePath(); !ca.empty())
		{
			setup = ::curl_easy_setopt(easy, CURLOPT_CAINFO, ca.c_str());
		}
#if defined(__APPLE__) && defined(CURLSSLOPT_NATIVE_CA)
		else
		{
			(void)::curl_easy_setopt(easy, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_NATIVE_CA));
		}
#endif
#endif
	}

	bool IsHeaderName(std::string_view name) noexcept
	{
		return !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) {
			return c > 0x20u && c < 0x7Fu && c != ':' && c != ';';
		});
	}

	bool IsHeaderValue(std::string_view value) noexcept
	{
		return value.find_first_of(std::string_view("\r\n\0", 3u)) == std::string_view::npos;
	}

	// curl's own copies of the headers. They hold the play key or the connection token, so the
	// text is wiped before the list is freed.
	class HeaderSlist
	{
	public:
		HeaderSlist() = default;
		HeaderSlist(const HeaderSlist&) = delete;
		HeaderSlist& operator=(const HeaderSlist&) = delete;
		~HeaderSlist()
		{
			for (curl_slist* node = m_list; node; node = node->next)
			{
				if (node->data)
					ChatCrypto::Wipe(node->data, std::strlen(node->data));
			}
			::curl_slist_free_all(m_list);
		}

		bool Add(std::string_view name, std::string_view value)
		{
			// An empty value ("Name:") suppresses curl's default header.
			std::string line;
			line.reserve(name.size() + 2u + value.size());
			line.append(name);
			line.append(value.empty() ? ":" : ": ");
			line.append(value);
			curl_slist* const grown = ::curl_slist_append(m_list, line.c_str());
			ChatCrypto::Wipe(line.data(), line.size());
			if (!grown)
				return false;
			m_list = grown;
			return true;
		}

		curl_slist* Get() const noexcept { return m_list; }

	private:
		curl_slist* m_list = nullptr;
	};

	bool BuildHeaders(const Request& req, HeaderSlist& out)
	{
		static const HeaderList kNone;
		const HeaderList& headers = req.headers ? *req.headers : kNone;
		const auto usable = [](const auto& h) { return IsHeaderName(h.first) && IsHeaderValue(h.second); };
		const auto has = [&](std::string_view name) {
			return std::any_of(headers.begin(), headers.end(),
				[&](const auto& h) { return usable(h) && EqualsNoCase(h.first, name); });
		};
		// Suppress headers curl synthesizes by default when the caller omitted them.
		for (const char* name : { "Accept", "Content-Type", "Expect" })
		{
			if (!has(name) && !out.Add(name, {}))
				return false;
		}
		for (auto it = headers.begin(); it != headers.end(); ++it)
		{
			if (!usable(*it))
				continue;
			const bool replaced = std::any_of(std::next(it), headers.end(),
				[&](const auto& h) { return usable(h) && EqualsNoCase(h.first, it->first); });
			if (!replaced && !out.Add(it->first, it->second))
				return false;
		}
		return true;
	}

	struct TransferState
	{
		const Request& req;
		const std::atomic<bool>& cancelled;
		Response& resp;
		CURL* easy = nullptr;
		Clock::time_point lastByte = Clock::now();
		bool headersDone = false;
		bool endedByUs = false;
	};

	void OnHeaderLine(TransferState& st, std::string_view line)
	{
		if (st.headersDone) // trailers
			return;
		if (line.substr(0u, 5u) == "HTTP/")
		{
			// A new header block: discard any interim 1xx response metadata.
			st.resp.etag.clear();
			return;
		}
		if (line == "\r\n" || line == "\n")
		{
			long status = 0;
			::curl_easy_getinfo(st.easy, CURLINFO_RESPONSE_CODE, &status);
			if (status < 200)
				return;
			st.headersDone = true;
			if (st.req.onResponse && !st.req.onResponse(static_cast<int>(status)))
				st.endedByUs = true;
			return;
		}
		const size_t colon = line.find(':');
		if (colon == std::string_view::npos || !EqualsNoCase(line.substr(0u, colon), "etag") || !st.resp.etag.empty())
			return;
		std::string_view value = line.substr(colon + 1u);
		constexpr std::string_view kSpace = " \t\r\n";
		const size_t first = value.find_first_not_of(kSpace);
		if (first == std::string_view::npos)
			return;
		value = value.substr(first, value.find_last_not_of(kSpace) - first + 1u);
		if (value.size() <= kMaxEtagBytes)
			st.resp.etag.assign(value);
	}

	void OnBodyChunk(TransferState& st, std::string_view chunk)
	{
		if (st.req.onBody)
		{
			if (!st.req.onBody(chunk))
				st.endedByUs = true;
			return;
		}
		const size_t room = st.req.maxBodyBytes - st.resp.body.size();
		st.resp.body.append(chunk.substr(0u, room));
		if (chunk.size() > room)
			st.endedByUs = true;
	}

	// Shared by both curl callbacks. Any return value other than the size ends the transfer.
	template<void (*Handler)(TransferState&, std::string_view)>
	size_t CurlDataCallback(char* data, size_t size, size_t count, void* user) noexcept
	{
		auto& st = *static_cast<TransferState*>(user);
		const size_t bytes = size * count;
		if (st.cancelled.load(std::memory_order_acquire))
			return CURL_WRITEFUNC_ERROR;
		st.lastByte = Clock::now();
		try
		{
			Handler(st, std::string_view(data, bytes));
		}
		catch (...)
		{
			// Must not unwind through curl's C frames.
			return CURL_WRITEFUNC_ERROR;
		}
		return st.endedByUs ? CURL_WRITEFUNC_ERROR : bytes;
	}

	// Checks what curl itself will connect to, so a URL the endpoint gate reads differently cannot
	// get plain HTTP to another host.
	bool InspectUrl(const std::string& url, bool& isLoopback)
	{
		const std::unique_ptr<CURLU, UrlDeleter> parsed(::curl_url());
		if (!parsed || ::curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), 0u) != CURLUE_OK)
			return false;
		const auto part = [&](CURLUPart which) {
			std::string out;
			char* text = nullptr;
			if (::curl_url_get(parsed.get(), which, &text, 0u) == CURLUE_OK && text)
				out = text;
			::curl_free(text);
			return out;
		};
		const std::string scheme = part(CURLUPART_SCHEME);
		const std::string host = part(CURLUPART_HOST);
		isLoopback = (host == "127.0.0.1" || host == "[::1]" || EqualsNoCase(host, "localhost"));
		return scheme == "https" || (scheme == "http" && isLoopback);
	}
} // namespace

Transfer::Transfer()
{
	static std::once_flag once;
	std::call_once(once, [] { (void)::curl_global_init(CURL_GLOBAL_DEFAULT); });
	m_multi = ::curl_multi_init();
#if LIBCURL_VERSION_NUM >= 0x081400
	// Otherwise cleanup joins the resolver thread, and a stop or a timeout would wait for a dead DNS server.
	if (m_multi)
		(void)::curl_multi_setopt(static_cast<CURLM*>(m_multi), CURLMOPT_QUICK_EXIT, 1L);
#endif
}

Transfer::~Transfer()
{
	if (m_multi)
		::curl_multi_cleanup(static_cast<CURLM*>(m_multi));
}

void Transfer::Cancel() noexcept
{
	m_cancelled.store(true, std::memory_order_release);
	if (m_multi)
		(void)::curl_multi_wakeup(static_cast<CURLM*>(m_multi));
}

Response Transfer::Perform(const Request& req)
{
	Response resp{};
	if (!smash4_online::is_allowed_https_endpoint(req.url))
	{
		resp.error = "disallowed url";
		return resp;
	}
	bool isLoopback = false;
	if (!InspectUrl(req.url, isLoopback))
	{
		resp.error = "invalid url";
		return resp;
	}
	if (req.method.empty() || !std::all_of(req.method.begin(), req.method.end(),
		[](unsigned char c) { return c >= 'A' && c <= 'Z'; }))
	{
		resp.error = "invalid method";
		return resp;
	}

	// Destroyed after the easy handle, which points at the list.
	HeaderSlist headers;
	char errorText[CURL_ERROR_SIZE]{};
	TransferState state{ req, m_cancelled, resp };
	CURLM* const multi = static_cast<CURLM*>(m_multi);
	const std::unique_ptr<CURL, EasyDeleter> easyOwner(::curl_easy_init());
	CURL* const easy = easyOwner.get();
	if (!multi || !easy || !BuildHeaders(req, headers))
	{
		resp.error = "curl setup failed";
		return resp;
	}
	state.easy = easy;

	CURLcode setup = CURLE_OK;
	const auto set = [&](CURLoption option, auto value) {
		if (setup == CURLE_OK)
			setup = ::curl_easy_setopt(easy, option, value);
	};
	set(CURLOPT_ERRORBUFFER, static_cast<char*>(errorText));
	set(CURLOPT_URL, req.url.c_str());
	set(CURLOPT_PROTOCOLS_STR, isLoopback ? "http,https" : "https");
	set(CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
	set(CURLOPT_SSL_VERIFYPEER, 1L);
	set(CURLOPT_SSL_VERIFYHOST, 2L);
	set(CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
	ConfigureTlsRoots(easy, setup);
	// Never follow a redirect: it would take the play key or the connection token to another host.
	set(CURLOPT_FOLLOWLOCATION, 0L);
	set(CURLOPT_NOSIGNAL, 1L);
	set(CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
	set(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
	if (isLoopback)
		set(CURLOPT_PROXY, "");
	set(CURLOPT_USERAGENT, req.userAgent.c_str());
	set(CURLOPT_HTTPHEADER, headers.Get());
	if (req.method == "POST" || !req.body.empty())
	{
		// Not copied by curl; the size is set first because the body need not end in NUL.
		set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
		set(CURLOPT_POSTFIELDS, req.body.empty() ? "" : req.body.data());
	}
	if (req.method == "HEAD")
		set(CURLOPT_NOBODY, 1L);
	else if (req.method != "POST")
		set(CURLOPT_CUSTOMREQUEST, req.method.c_str());
	set(CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(req.connectTimeoutMs));
	set(CURLOPT_TIMEOUT_MS, static_cast<long>(req.totalTimeoutMs));
	set(CURLOPT_HEADERFUNCTION, &CurlDataCallback<OnHeaderLine>);
	set(CURLOPT_HEADERDATA, static_cast<void*>(&state));
	set(CURLOPT_WRITEFUNCTION, &CurlDataCallback<OnBodyChunk>);
	set(CURLOPT_WRITEDATA, static_cast<void*>(&state));
	if (setup != CURLE_OK)
	{
		resp.error = std::string("curl setup failed: ") + ::curl_easy_strerror(setup);
		return resp;
	}
	if (const CURLMcode rc = ::curl_multi_add_handle(multi, easy); rc != CURLM_OK)
	{
		resp.error = ::curl_multi_strerror(rc);
		return resp;
	}
	struct Detach
	{
		CURLM* multi;
		CURL* easy;
		~Detach() { ::curl_multi_remove_handle(multi, easy); }
	} const detach{ multi, easy };

	bool bodySent = false;
	state.lastByte = Clock::now();
	for (;;)
	{
		if (m_cancelled.load(std::memory_order_acquire) || (req.shouldAbort && req.shouldAbort()))
		{
			resp.cancelled = true;
			resp.error = "cancelled";
			break;
		}
		int running = 0;
		CURLMcode rc = ::curl_multi_perform(multi, &running);
		if (rc != CURLM_OK)
		{
			resp.error = ::curl_multi_strerror(rc);
			break;
		}
		if (!bodySent && req.onBodySent)
		{
			curl_off_t sent = 0;
			::curl_easy_getinfo(easy, CURLINFO_SIZE_UPLOAD_T, &sent);
			if (sent >= static_cast<curl_off_t>(req.body.size()))
			{
				bodySent = true;
				req.onBodySent();
			}
		}
		if (running == 0)
		{
			int left = 0;
			const CURLMsg* const msg = ::curl_multi_info_read(multi, &left);
			const CURLcode result = (msg && msg->msg == CURLMSG_DONE) ? msg->data.result : CURLE_FAILED_INIT;
			if (m_cancelled.load(std::memory_order_acquire))
			{
				resp.cancelled = true;
				resp.error = "cancelled";
			}
			else if (result != CURLE_OK && !state.endedByUs)
			{
				resp.error = "(" + std::to_string(static_cast<int>(result)) + ") " +
					(errorText[0] != '\0' ? errorText : ::curl_easy_strerror(result));
			}
			break;
		}

		int waitMs = req.shouldAbort ? kAbortPollMs : kMaxPollMs;
		if (req.idleTimeoutMs != 0u)
		{
			const auto idleMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - state.lastByte).count();
			const auto leftMs = static_cast<long long>(req.idleTimeoutMs) - idleMs;
			if (leftMs <= 0)
			{
				resp.error = "no data for " + std::to_string(req.idleTimeoutMs) + " ms";
				break;
			}
			waitMs = static_cast<int>(std::min<long long>(waitMs, leftMs));
		}
		rc = ::curl_multi_poll(multi, nullptr, 0u, waitMs, nullptr);
		if (rc != CURLM_OK)
		{
			resp.error = ::curl_multi_strerror(rc);
			break;
		}
	}

	long status = 0;
	::curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
	resp.status = (status >= 200) ? static_cast<int>(status) : 0;
	return resp;
}
} // namespace ForGloryOnline::CurlHttp
