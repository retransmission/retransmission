// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <compare>
#include <condition_variable>
#include <cstddef>
#include <cstdint> // for uint64_t
#include <deque>
#include <functional>
#include <list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h> // setsockopt, SOL_SOCKET, SO_RC...
#endif

#include <curl/curl.h>

#include <fmt/format.h>

#include <small/vector.hpp>

#include "libtransmission/env.h"
#include "libtransmission/log.h"
#include "libtransmission/lru-cache.h"
#include "libtransmission/net.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/utils.h"
#include "libtransmission/version.h"
#include "libtransmission/web.h"
#include "libtransmission/web-utils.h"

using namespace std::literals;

// ---

namespace
{
namespace curl_helpers
{

struct ShareDeleter {
    void operator()(CURLSH* shared)
    {
        if (shared == nullptr) {
            return;
        }

        [[maybe_unused]] auto const status = curl_share_cleanup(shared);
        TR_ASSERT(status == CURLSHE_OK);
    }
};

using shared_unique_ptr = std::unique_ptr<CURLSH, ShareDeleter>;

struct MultiDeleter {
    void operator()(CURLM* multi) const
    {
        if (multi == nullptr) {
            return;
        }

        [[maybe_unused]] auto const status = curl_multi_cleanup(multi);
        TR_ASSERT(status == CURLM_OK);
    }
};

using multi_unique_ptr = std::unique_ptr<CURLM, MultiDeleter>;

struct EasyDeleter {
    void operator()(CURL* val) const noexcept
    {
        if (val != nullptr) {
            curl_easy_cleanup(val);
        }
    }
};

using easy_unique_ptr = std::unique_ptr<CURL, EasyDeleter>;

struct UrlDeleter {
    void operator()(CURLU* const url) const noexcept
    {
        if (url != nullptr) {
            curl_url_cleanup(url);
        }
    }
};

using url_unique_ptr = std::unique_ptr<CURLU, UrlDeleter>;

struct StrDeleter {
    void operator()(char* const str) const noexcept
    {
        if (str != nullptr) {
            curl_free(str);
        }
    }
};

using str_unique_ptr = std::unique_ptr<char, StrDeleter>;

[[nodiscard]] str_unique_ptr get_url_part(
    url_unique_ptr const& url,
    CURLUPart const part,
    unsigned int const flags = 0U) noexcept
{
    char* str = nullptr;
    return curl_url_get(url.get(), part, &str, flags) == CURLUE_OK ? str_unique_ptr{ str } : nullptr;
}

[[nodiscard]] url_unique_ptr parse_url(char const* const url, unsigned int const flags) noexcept
{
    if (auto u = url_unique_ptr{ curl_url() }; u && curl_url_set(u.get(), CURLUPART_URL, url, flags) == CURLUE_OK) {
        return u;
    }
    return {};
}

[[nodiscard]] std::optional<std::string> get_env(char const* const name)
{
    if (auto const val = str_unique_ptr{ curl_getenv(name) }; val) {
        return std::string{ val.get() };
    }
    return {};
}

struct Route {
    tr_web::BindAddresses bind_addresses;
    std::optional<std::string> bind_interface;
    std::optional<std::string> proxy_url;
    std::optional<std::string> unix_socket_path;

    [[nodiscard]] bool operator==(Route const&) const = default;
    [[nodiscard]] auto operator<=>(Route const&) const = default;
};

struct MultiPoolNode {
    multi_unique_ptr multi;
    Route route;
    int n_running = 0;
    bool retired = false; // takes no new tasks: the network changed since it was made
};

// Whether libcurl was built with both a default CURLOPT_CAINFO and a default CURLOPT_CAPATH
[[nodiscard]] bool has_default_ca_file_and_path() noexcept
{
#if LIBCURL_VERSION_NUM >= 0x075400 /* 7.84.0 */
    // CURLINFO_CAINFO and CURLINFO_CAPATH report the build's defaults, whatever the handle's options
    auto const easy = easy_unique_ptr{ curl_easy_init() };
    char* file = nullptr;
    char* path = nullptr;
    return easy != nullptr && curl_easy_getinfo(easy.get(), CURLINFO_CAINFO, &file) == CURLE_OK && file != nullptr &&
        curl_easy_getinfo(easy.get(), CURLINFO_CAPATH, &path) == CURLE_OK && path != nullptr;
#else
    return false;
#endif
}

} // namespace curl_helpers
} // namespace

// ---

class tr_web::Impl
{
public:
    explicit Impl(Mediator& mediator_in)
        : mediator{ mediator_in }
    {
        auto const curl_version_num = get_curl_version();
        if (curl_version_num < TR_CURL_MINIMUM_VERSION_NUM) {
            tr_logAddWarn("Consider upgrading your curl installation.");
            tr_logAddWarn(
                fmt::format(
                    "The minimum supported version is {curl_version}, you might face unexpected behaviour.",
                    fmt::arg("curl_version", TR_CURL_MINIMUM_VERSION)));
        }

        if (curl_version_num == 0x080901) {
            tr_logAddWarn("Consider upgrading your curl installation.");
            tr_logAddWarn(
                fmt::format(
                    "curl {curl_version} is prone to SIGPIPE crashes. {details_url}",
                    fmt::arg("curl_version", "8.9.1"),
                    fmt::arg("details_url", "https://github.com/transmission/transmission/issues/7035")));
        }

        if (curl_version_num == 0x080B01) {
            tr_logAddWarn("Consider upgrading your curl installation.");
            tr_logAddWarn(
                fmt::format(
                    "curl {curl_version} is prone to an eventfd double close vulnerability that might cause SIGABRT "
                    "crashes for the daemon systemd service. {details_url}",
                    fmt::arg("curl_version", "8.11.1"),
                    fmt::arg("details_url", "https://curl.se/docs/CVE-2025-0665.html")));
        }

        if (auto bundle = tr_env_get_string("CURL_CA_BUNDLE"); !std::empty(bundle)) {
            curl_ca_bundle = std::move(bundle);
        }

        if (curl_ssl_verify) {
            auto const* bundle = std::empty(curl_ca_bundle) ? "none" : curl_ca_bundle.c_str();
            tr_logAddInfo(
                fmt::format("Will verify tracker certs using envvar CURL_CA_BUNDLE: {bundle}", fmt::arg("bundle", bundle)));
            tr_logAddInfo("NB: this only works if you built against libcurl with openssl or gnutls, NOT nss");
            tr_logAddInfo("NB: Invalid certs will appear as 'Could not connect to tracker' like many other errors");
        }

        if (auto const& file = mediator.cookieFile(); file) {
            this->cookie_file = *file;
        }

        if (auto const& ua = mediator.userAgent(); ua) {
            this->user_agent = *ua;
        }

        auto const lock = std::unique_lock{ tasks_mutex_ };
        curl_thread = std::make_unique<std::thread>(&Impl::curlThreadFunc, this);
    }

    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;

    ~Impl()
    {
        stop();
    }

    void stop()
    {
        if (curl_thread && curl_thread->joinable()) {
            startShutdown(0ms);
            curl_thread->join();
        }
    }

    void wake_curl_thread()
    {
        queued_tasks_cv_.notify_one();
        auto const lock = std::unique_lock{ multi_pool_mutex_ };
        for (auto const& node : multi_pool_) {
            curl_multi_wakeup(node.multi.get());
        }
    }

    void startShutdown(std::chrono::milliseconds deadline)
    {
        // the deadline must be set under the mutex: curlThreadFunc() decides
        // whether to sleep by testing it, so an unsynchronized store could
        // land between that test and the sleep and never be noticed
        {
            auto const lock = std::unique_lock{ tasks_mutex_ };
            deadline_ns_ = to_ns(mediator.now() + deadline);
            wake_pending_.store(true, std::memory_order_release);
        }
        wake_curl_thread();
    }

    void fetch(FetchOptions&& options)
    {
        auto binding = mediator.binding();
        auto route = curl_helpers::Route{
            .bind_addresses = std::move(binding.bind_addresses),
            .bind_interface = std::move(binding.bind_interface),
            .proxy_url = mediator.proxyUrl(),
            .unix_socket_path = options.unix_socket_path,
        };
        {
            auto lock = std::unique_lock{ tasks_mutex_ };

            if (deadline_exists()) { // no new tasks once shutdown has begun
                lock.unlock(); // the callback may call fetch()

                // answer as a failed connection so callers' fallback chains end
                if (options.done_func) {
                    auto response = FetchResponse{};
                    response.request_url = options.url;
                    response.errmsg = "fetch refused: shutting down";
                    response.user_data = options.done_func_user_data;
                    mediator.run(std::move(options.done_func), std::move(response));
                }
                return;
            }

            auto& task = queued_tasks_.emplace_back(*this, std::move(options), std::move(route), binding.generation);
            task.self = std::prev(std::end(queued_tasks_));
            if (wake_pending_.exchange(true, std::memory_order_release)) {
                return;
            }
        }
        wake_curl_thread();
    }

    [[nodiscard]] static bool is_blocked(curl_helpers::Route const& route)
    {
        return route.bind_interface && tr_net_interface_is_blocked(*route.bind_interface);
    }

    // Callers pass their lock to prove they hold tasks_mutex_.
    [[nodiscard]] bool is_idle([[maybe_unused]] std::unique_lock<std::mutex> const& lock) const noexcept
    {
        TR_ASSERT(lock.owns_lock() && lock.mutex() == &tasks_mutex_);
        return std::empty(queued_tasks_) && n_unfinished_ == 0U;
    }

    [[nodiscard]] bool is_idle() const
    {
        auto const lock = std::unique_lock{ tasks_mutex_ };
        return is_idle(lock);
    }

    using Clock = std::chrono::steady_clock;

    class Task;
    struct Host;
    using Deadlines = std::multimap<Clock::time_point, Task*>;

    class Task
    {
    public:
        Task(tr_web::Impl& impl_in, tr_web::FetchOptions&& options_in, curl_helpers::Route route_in, uint64_t generation_in)
            : impl{ impl_in }
            , route{ std::move(route_in) }
            , generation{ generation_in }
            , options_{ std::move(options_in) }
        {
            response.request_url = options_.url;
            response.user_data = options_.done_func_user_data;
        }

        // Some of the curl_easy_setopt() args took a pointer to this task.
        // Disable moving so that we don't accidentally invalidate those pointers.
        Task(Task&&) = delete;
        Task(Task const&) = delete;
        Task& operator=(Task&&) = delete;
        Task& operator=(Task const&) = delete;

        ~Task()
        {
            if (multi_ != nullptr) {
                curl_multi_remove_handle(multi_, easy());
            }

            if (easy_) {
                impl.paused_easy_handles.erase(easy());
                easy_.reset();
            }

            if (req_header_slist_ != nullptr) {
                curl_slist_free_all(req_header_slist_);
            }
        }

        [[nodiscard]] constexpr CURL* easy() const
        {
            return easy_.get();
        }

        [[nodiscard]] CURL* init_easy() noexcept
        {
            easy_.reset(curl_easy_init());
            return easy();
        }

        [[nodiscard]] constexpr bool started() const noexcept
        {
            return multi_ != nullptr;
        }

        [[nodiscard]] CURLMcode set_multi(CURLM* const multi) noexcept
        {
            auto const status = curl_multi_add_handle(multi, easy());
            if (status == CURLM_OK) {
                multi_ = multi;
            }
            return status;
        }

        void set_error(CURLcode const code)
        {
            response.errmsg = fmt::format("curl error: {} ({})", curl_easy_strerror(code), std::to_underlying(code));

            if (code == CURLE_COULDNT_CONNECT) {
                response.failure = FetchResponse::Failure::CouldNotConnect;
            } else if (
                code == CURLE_GOT_NOTHING || code == CURLE_PARTIAL_FILE || code == CURLE_RECV_ERROR ||
                code == CURLE_SEND_ERROR) {
                response.failure = FetchResponse::Failure::ConnectionLost;
            }
        }

        // Read-only view of the fetch options. initEasy() and the curl
        // callbacks read fields (url, body, timeout_secs, ...) directly.
        [[nodiscard]] constexpr FetchOptions const& options() const
        {
            return options_;
        }

        // Build the curl_slist of request headers (owned by this Task) and
        // return it, or nullptr if there are none to send.
        [[nodiscard]] curl_slist* make_request_headers()
        {
            for (auto const& [name, value] : options_.headers) {
                req_header_slist_ = curl_slist_append(req_header_slist_, fmt::format("{:s}: {:s}", name, value).c_str());
            }

            return req_header_slist_;
        }

        [[nodiscard]] constexpr auto ipProtocol() const
        {
            switch (options_.ip_proto) {
            case FetchOptions::IPProtocol::V4:
                return CURL_IPRESOLVE_V4;
            case FetchOptions::IPProtocol::V6:
                return CURL_IPRESOLVE_V6;
            default:
                return CURL_IPRESOLVE_WHATEVER;
            }
        }

        [[nodiscard]] std::optional<tr_address> bind_address(tr_address_type const type) const
        {
            return route.bind_addresses[type].and_then(&tr_address::from_string);
        }

        [[nodiscard]] bool add_data(void const* data, size_t const n_bytes)
        {
            // Needed for curl < 8.4.0, newer versions handles this for us
            if (auto const max = options().effective_max_file_size();
                max != 0U && (response.body.size() > max || n_bytes > max - response.body.size())) {
                tr_logAddWarn(
                    fmt::format(
                        "Aborting request: response body exceeded max size of {max_file_size} bytes",
                        fmt::arg("max_file_size", max)));
                return false;
            }

            response.body.append(static_cast<char const*>(data), n_bytes);
            tr_logAddTrace(fmt::format("wrote {} bytes to task {}'s buffer", n_bytes, fmt::ptr(this)));

            if (options_.on_data_received) {
                options_.on_data_received(n_bytes);
            }

            return true;
        }

        void add_response_header(std::string_view line)
        {
            if (auto const parsed = tr_httpParseHeaderLine(line); parsed) {
                // store the name lowercased for case-insensitive lookup
                response.headers.insert_or_assign(tr_strlower(parsed->first), std::string{ parsed->second });
            }
        }

        void done()
        {
            if (!options_.done_func) {
                return;
            }

            impl.mediator.run(std::move(options_.done_func), std::move(this->response));
            options_.done_func = {};
        }

        tr_web::Impl& impl;
        tr_web::FetchResponse response;
        curl_helpers::Route const route;
        uint64_t const generation; // see tr_web::Binding

        // The task's place in whichever list holds it: queued_tasks_, its
        // host's waiting list, or running_tasks_. Splicing keeps it valid.
        std::list<Task>::iterator self;

        // The rest are the web thread's, set once the task leaves queued_tasks_.

        Host* host = nullptr;
        std::optional<Deadlines::iterator> waiting_deadline; // while it waits, unless it never times out
        bool is_https = false;
        bool counted = false; // counts toward its host's n_solo or n_piped
        bool pipewait = false; // started with CURLOPT_PIPEWAIT

    private:
        tr_web::FetchOptions options_;

        curl_helpers::easy_unique_ptr easy_;
        CURLM* multi_ = nullptr;

        curl_slist* req_header_slist_ = nullptr;
    };

    static auto constexpr NumIpProtocols = size_t{ 3 }; // FetchOptions::IPProtocol: ANY, V4, V6

    struct Pool;

    // The tasks that share a multi's per-host connection limit. Web thread only.
    struct Host {
        Pool* pool = nullptr;
        std::string_view key; // its key in pool->hosts
        std::list<Task> waiting; // oldest first
        size_t n_tasks = 0; // tasks that point here, waiting or started
        size_t n_solo = 0; // started tasks in active multis without CURLOPT_PIPEWAIT
        std::array<size_t, NumIpProtocols> n_piped = {}; // started tasks in active multis with CURLOPT_PIPEWAIT, by ip_proto
        size_t n_connections = 0; // what n_solo and n_piped need: see connections_for()
        bool multiplexes = false; // its last reply to an unredirected fetch came over HTTP/2 or later
        bool in_turns = false; // in pool->turns
    };

    // Connection accounting for one non-retired multi (one Route). Web thread only.
    struct Pool {
        std::map<std::string, Host, std::less<>> hosts;
        std::deque<Host*> turns; // the hosts with waiting tasks, next first
        std::deque<Host*> blocked; // scratch deque reused by start_waiting()
        size_t n_connections = 0; // the sum of hosts' n_connections
        bool try_start = false; // set when there may be room for waiting tasks
    };

    [[nodiscard]] static unsigned int get_curl_version() noexcept
    {
        static auto const ver = curl_version_info(CURLVERSION_NOW)->version_num;
        return ver;
    }

    // https://github.com/curl/curl/issues/10936
    [[nodiscard]] static bool check_curl_gh10936() noexcept
    {
        static bool const in_range = 0x075700 /* 7.87.0 */ <= get_curl_version() && get_curl_version() <= 0x080500 /* 8.5.0 */;
        return in_range;
    }

    // https://github.com/curl/curl/issues/6312
    [[nodiscard]] static bool check_curl_gh6312() noexcept
    {
        static bool const in_range = 0x074700 /* 7.71.0 */ <= get_curl_version() && get_curl_version() <= 0x074a00 /* 7.74.0 */;
        return in_range;
    }

    // https://curl.se/docs/CVE-2026-92392.html
    [[nodiscard]] static bool check_curl_cve_2026_92392() noexcept
    {
        static auto const version = get_curl_version();
        static bool const in_range = 0x080c00 /* 8.12.0 */ <= version && version <= 0x081600 /* 8.22.0 */ &&
            (version < 0x080e03 /* 8.14.3 */ || version >= 0x080f00 /* 8.15.0 */) &&
            (version < 0x081002 /* 8.16.2 */ || version >= 0x081100 /* 8.17.0 */) &&
            (version < 0x081402 /* 8.20.2 */ || version >= 0x081500 /* 8.21.0 */);
        return in_range;
    }

    // https://github.com/curl/curl/issues/14899
    [[nodiscard]] static bool check_curl_gh14899() noexcept
    {
        static bool const in_range = get_curl_version() < 0x080a01 /* 8.10.1 */;
        return in_range;
    }

    static auto constexpr BandwidthPauseMsec = long{ 500 };
    static auto constexpr DnsCacheTimeoutSecs = long{ 60 * 60 };
    static auto constexpr MaxRedirects = long{ 10 };
    static auto constexpr MaxCachedConnections = static_cast<long>(MaxTotalConnections);
    static auto constexpr MaxStreamsPerConnection = size_t{ 100 }; // libcurl's default
    static auto constexpr MaxlifetimeConn = long{ 24 * 60 * 60 }; // default since curl 8.17.0, disabled by default before
    static auto constexpr MaxTimeoutMs = std::chrono::milliseconds{ std::min<int64_t>(
        std::numeric_limits<long>::max(),
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration::max() / 2).count()) };
#ifdef _WIN32
    static long constexpr NativeCa = CURLSSLOPT_NATIVE_CA; // int before curl 8.15, long from 8.15 on
#endif

    bool const curl_verbose = tr_env_key_exists("TR_CURL_VERBOSE");
    bool const curl_ssl_verify = !tr_env_key_exists("TR_CURL_SSL_NO_VERIFY");
    bool const curl_proxy_ssl_verify = !tr_env_key_exists("TR_CURL_PROXY_SSL_NO_VERIFY");
    bool const curl_avoid_http2 = check_curl_gh10936() || check_curl_gh6312(); // both related to curl http2 bugs
    bool const curl_avoid_http2_uploads = check_curl_cve_2026_92392(); // curl http2 bug that only affects uploads
    bool const curl_dont_limit_range_requests = check_curl_gh14899();
    bool const curl_has_default_ca_file_and_path = curl_helpers::has_default_ca_file_and_path();

    Mediator& mediator;

    std::string curl_ca_bundle;
    std::optional<std::string> const env_http_proxy = curl_helpers::get_env("http_proxy");
    std::optional<std::string> const env_ftp_proxy = curl_helpers::get_env("ftp_proxy").or_else([] {
        return curl_helpers::get_env("FTP_PROXY");
    });
    std::optional<std::string> const env_all_proxy = curl_helpers::get_env("all_proxy").or_else([] {
        return curl_helpers::get_env("ALL_PROXY");
    });
    std::optional<std::string> const env_no_proxy = curl_helpers::get_env("no_proxy").or_else([] {
        return curl_helpers::get_env("NO_PROXY");
    });

    std::string cookie_file;
    std::string user_agent;

    std::unique_ptr<std::thread> curl_thread;

    // if unset: steady-state, all is good
    // if set: refuse new tasks and cancel running ones not marked finish_at_shutdown
    // if set and deadline reached: kill all remaining tasks
    static auto constexpr NoDeadline = std::chrono::nanoseconds::rep{ 0 };

    std::atomic<std::chrono::nanoseconds::rep> deadline_ns_ = {}; // NOLINT(readability-redundant-member-init)

    [[nodiscard]] static std::chrono::nanoseconds::rep to_ns(Clock::time_point tp)
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
    }

    [[nodiscard]] auto deadline_ns() const
    {
        return deadline_ns_.load();
    }

    [[nodiscard]] bool deadline_exists() const
    {
        return deadline_ns() != NoDeadline;
    }

    [[nodiscard]] bool deadline_reached() const
    {
        return deadline_exists() && deadline_ns() <= to_ns(mediator.now());
    }

    static size_t onDataReceived(void* data, size_t size, size_t nmemb, void* vtask)
    {
        size_t const bytes_used = size * nmemb;
        auto* task = static_cast<Task*>(vtask);
        TR_ASSERT(std::this_thread::get_id() == task->impl.curl_thread->get_id());

        if (task->options().range) {
            // https://curl.se/libcurl/c/CURLINFO_RESPONSE_CODE.html
            // "The stored value will be zero if no server response code has been received"
            static auto constexpr NoResponseCode = 0L;
            static auto constexpr PartialContentResponseCode = 206L;

            // Test for webservers that don't support partial-content, see GH #4595
            auto code = long{};
            (void)curl_easy_getinfo(task->easy(), CURLINFO_RESPONSE_CODE, &code);
            if (code != NoResponseCode && code != PartialContentResponseCode) {
                tr_logAddWarn(
                    fmt::format(
                        "Couldn't fetch '{url}': expected HTTP response code {expected_code}, got {actual_code}",
                        fmt::arg("url", task->options().url),
                        fmt::arg("expected_code", PartialContentResponseCode),
                        fmt::arg("actual_code", code)));

                // Tell curl to error out. Returning anything that's not
                // `bytes_used` signals an error and causes the transfer
                // to be aborted w/CURLE_WRITE_ERROR.
                return bytes_used + 1;
            }
        }

        if (auto const& tag = task->options().speed_limit_tag; tag) {
            // If this is more bandwidth than is allocated for this tag,
            // then pause the torrent for a tick. curl will deliver `data`
            // again when the transfer is unpaused.
            if (task->impl.mediator.clamp(*tag, bytes_used) < bytes_used) {
                task->impl.paused_easy_handles.emplace(task->easy(), tr_time_msec() + BandwidthPauseMsec);
                return CURL_WRITEFUNC_PAUSE;
            }
        }

        if (!task->add_data(data, bytes_used)) {
            // Tell curl to error out. Failed to add data to the buffer
            return bytes_used + 1;
        }

        return bytes_used;
    }

    static size_t on_header_received(char* const data, size_t const size, size_t const nmemb, void* const vtask)
    {
        size_t const bytes = size * nmemb;
        auto* const task = static_cast<Task*>(vtask);
        TR_ASSERT(std::this_thread::get_id() == task->impl.curl_thread->get_id());

        task->add_response_header(std::string_view{ data, bytes });
        return bytes;
    }

    static curl_socket_t open_socket(void* const vtask, curlsocktype /*purpose*/, curl_sockaddr* const address)
    {
        auto const task = static_cast<Task const*>(vtask);
        TR_ASSERT(std::this_thread::get_id() == task->impl.curl_thread->get_id());

        auto const sock = ::socket(address->family, address->socktype, address->protocol);
        if (!is_valid_socket(sock)) {
            return CURL_SOCKET_BAD;
        }

        if (address->family == AF_INET || address->family == AF_INET6) {
            // Pin and bind the socket as peer sockets are, or fail as they do where
            // interfaces can't be bound. curl's own CURLOPT_INTERFACE isn't enough: on
            // macOS it binds only the interface's address, leaving the egress interface
            // to routing.
            if (auto const& bind_interface = task->route.bind_interface;
                bind_interface && !tr_netSetSocketInterface(sock, tr_af_to_ip_protocol(address->family), *bind_interface)) {
                tr_net_close_socket(sock);
                return CURL_SOCKET_BAD;
            }

            if (auto const bind_addr = task->bind_address(tr_af_to_ip_protocol(address->family))) {
#ifdef IP_BIND_ADDRESS_NO_PORT
                static constexpr int One = 1;
                (void)::setsockopt(sock, SOL_IP, IP_BIND_ADDRESS_NO_PORT, reinterpret_cast<char const*>(&One), sizeof(One));
#endif

                auto const [bind_ss, bind_sslen] = tr_socket_address::to_sockaddr(*bind_addr, tr_port{});
                if (::bind(sock, reinterpret_cast<sockaddr const*>(&bind_ss), bind_sslen) != 0) {
                    auto const err = sockerrno;
                    tr_logAddWarn(
                        fmt::format(
                            "Couldn't bind to {address}: {error} ({error_code})",
                            fmt::arg("address", bind_addr->display_name()),
                            fmt::arg("error", tr_net_strerror(err)),
                            fmt::arg("error_code", err)));
                    tr_net_close_socket(sock);
                    return CURL_SOCKET_BAD;
                }
            }
        }

        // Ignore the sockopt() return values -- these are suggestions
        // rather than hard requirements & it's OK for them to fail
        if (auto const& buf = task->options().sndbuf; buf) {
            (void)::setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char const*>(&*buf), sizeof(*buf));
        }
        if (auto const& buf = task->options().rcvbuf; buf) {
            (void)::setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char const*>(&*buf), sizeof(*buf));
        }

        return sock;
    }

    // `timeout` is what remains of the task's own: 0 for none.
    [[nodiscard]] bool initEasy(Task& task, std::chrono::milliseconds const timeout)
    {
        TR_ASSERT(std::this_thread::get_id() == curl_thread->get_id());
        TR_ASSERT(!is_blocked(task.route));
        auto* const share = share_for(task.route);
        auto* const e = task.init_easy();
        if (share == nullptr || e == nullptr) {
            return false;
        }

        // N.B. DO NOT set CURLOPT_LOCALPORT, CURLOPT_LOCALPORTRANGE, or CURLOPT_INTERFACE.
        // curl applies them to every socket it opens regardless of the address family it
        // resolved, and binds after open_socket(), which has already pinned the interface
        // and bound the address of the socket's family.
        // Separate multi handles isolate the connection caches for different routes.

        (void)curl_easy_setopt(e, CURLOPT_SHARE, share);
        (void)curl_easy_setopt(e, CURLOPT_DNS_CACHE_TIMEOUT, DnsCacheTimeoutSecs);
        (void)curl_easy_setopt(e, CURLOPT_AUTOREFERER, 1L);
        (void)curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "");
        (void)curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 1L);
#if LIBCURL_VERSION_NUM >= 0x075000 /* 7.80.0 */
        (void)curl_easy_setopt(e, CURLOPT_MAXLIFETIME_CONN, MaxlifetimeConn);
#endif
        (void)curl_easy_setopt(e, CURLOPT_MAXREDIRS, MaxRedirects);
        (void)curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075700 /* 7.87.0 */
        // when a task is cancelled or times out while its host is still
        // resolving, detach the resolver thread instead of waiting on it
        (void)curl_easy_setopt(e, CURLOPT_QUICK_EXIT, 1L);
#endif
        (void)curl_easy_setopt(e, CURLOPT_PRIVATE, &task);
        (void)curl_easy_setopt(e, CURLOPT_IPRESOLVE, task.ipProtocol());
        (void)curl_easy_setopt(e, CURLOPT_OPENSOCKETDATA, &task);
        (void)curl_easy_setopt(e, CURLOPT_OPENSOCKETFUNCTION, open_socket);

        // per-request override falls back to the env-var-driven default
        auto const ssl_verify = task.options().ssl_verify.value_or(curl_ssl_verify);
        if (!ssl_verify) {
            (void)curl_easy_setopt(e, CURLOPT_CAINFO, nullptr);
            (void)curl_easy_setopt(e, CURLOPT_CAPATH, nullptr);
            (void)curl_easy_setopt(e, CURLOPT_SSL_VERIFYHOST, 0L);
            (void)curl_easy_setopt(e, CURLOPT_SSL_VERIFYPEER, 0L);
        } else if (!std::empty(curl_ca_bundle)) {
            (void)curl_easy_setopt(e, CURLOPT_CAINFO, curl_ca_bundle.c_str());
        } else {
            // libcurl skips its CA cache when a CA path is set (GnuTLS and wolfSSL, or OpenSSL in libcurl before 8.23),
            // so every new connection would reload the CA file. Trust the built-in CA file alone:
            // Debian and Ubuntu default to both, and update-ca-certificates writes the same CAs to each.
            if (curl_has_default_ca_file_and_path) {
                (void)curl_easy_setopt(e, CURLOPT_CAPATH, nullptr);
            }

#ifdef _WIN32
            // Windows keeps its CAs in the system cert stores, which TLS backends such as OpenSSL do not read unasked.
            // Not set on other platforms: libcurl never caches a CA store built with CURLSSLOPT_NATIVE_CA.
            (void)curl_easy_setopt(e, CURLOPT_SSL_OPTIONS, NativeCa);
#endif
        }

        if (!curl_proxy_ssl_verify) {
            (void)curl_easy_setopt(e, CURLOPT_PROXY_SSL_VERIFYHOST, 0L);
            (void)curl_easy_setopt(e, CURLOPT_PROXY_SSL_VERIFYPEER, 0L);
        } else if (!std::empty(curl_ca_bundle)) {
            (void)curl_easy_setopt(e, CURLOPT_PROXY_CAINFO, curl_ca_bundle.c_str());
        } else {
            // HTTPS proxies trust the same CAs as servers above
            if (curl_has_default_ca_file_and_path) {
                (void)curl_easy_setopt(e, CURLOPT_PROXY_CAPATH, nullptr);
            }

#ifdef _WIN32
            (void)curl_easy_setopt(e, CURLOPT_PROXY_SSL_OPTIONS, NativeCa);
#endif
        }

        if (auto const& ua = user_agent; !std::empty(ua)) {
            (void)curl_easy_setopt(e, CURLOPT_USERAGENT, ua.c_str());
        }

        (void)curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, static_cast<long>(std::clamp(timeout, 0ms, MaxTimeoutMs).count()));
        (void)curl_easy_setopt(e, CURLOPT_URL, task.options().url.c_str());
        if (auto const& socket_path = task.options().unix_socket_path; socket_path) {
            (void)curl_easy_setopt(e, CURLOPT_UNIX_SOCKET_PATH, socket_path->c_str());
        }
        (void)curl_easy_setopt(e, CURLOPT_VERBOSE, task.options().verbose.value_or(curl_verbose) ? 1L : 0L);
        (void)curl_easy_setopt(e, CURLOPT_WRITEDATA, &task);
        (void)curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, &tr_web::Impl::onDataReceived);

        if (auto const& cookies = task.options().cookies; cookies) {
            (void)curl_easy_setopt(e, CURLOPT_COOKIE, cookies->c_str());
        }

        if (auto const& file = cookie_file; !std::empty(file)) {
            (void)curl_easy_setopt(e, CURLOPT_COOKIEFILE, file.c_str());
        }

        if (auto const& body = task.options().body) {
            // send the request as an HTTP POST with this body.
            // set CURLOPT_POSTFIELDSIZE before CURLOPT_COPYPOSTFIELDS so that
            // curl copies the body binary-safely rather than via strlen().
            (void)curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE, static_cast<long>(std::size(*body)));
            (void)curl_easy_setopt(e, CURLOPT_COPYPOSTFIELDS, std::data(*body));
        }

        // NOLINTNEXTLINE(misc-const-correctness)
        if (auto* const headers = task.make_request_headers()) {
            (void)curl_easy_setopt(e, CURLOPT_HTTPHEADER, headers);
        }

        if (auto const& username = task.options().username) {
            (void)curl_easy_setopt(e, CURLOPT_USERNAME, username->c_str());

            // curl defaults the password to blank, so only set it when we have one
            if (auto const& password = task.options().password) {
                (void)curl_easy_setopt(e, CURLOPT_PASSWORD, password->c_str());
            }
        }

        if (task.options().auth_scheme == FetchOptions::AuthScheme::Any) {
            // negotiate whatever scheme the server offers rather than Basic-only
            (void)curl_easy_setopt(e, CURLOPT_HTTPAUTH, CURLAUTH_ANY);
        }

        if (auto const& netrc = task.options().netrc_file) {
            (void)curl_easy_setopt(e, CURLOPT_NETRC, CURL_NETRC_OPTIONAL);
            if (!std::empty(*netrc)) {
                (void)curl_easy_setopt(e, CURLOPT_NETRC_FILE, netrc->c_str());
            }
        }

        (void)curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, &tr_web::Impl::on_header_received);
        (void)curl_easy_setopt(e, CURLOPT_HEADERDATA, &task);

        if (task.route.proxy_url) {
            (void)curl_easy_setopt(e, CURLOPT_PROXY, task.route.proxy_url->c_str());
        } else {
            (void)curl_easy_setopt(e, CURLOPT_PROXY, nullptr);
        }

        if (auto const& range = task.options().range) {
            // don't bother asking the server to compress webseed fragments
            (void)curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "identity");
            (void)curl_easy_setopt(e, CURLOPT_HTTP_CONTENT_DECODING, 0L);

            // don't send a Referer when following redirects for webseed fragments.
            // Some hosts ignore the Range header and reply 200 with the whole
            // file when the request has a cross-site Referer.
            (void)curl_easy_setopt(e, CURLOPT_AUTOREFERER, 0L);

            // set the range request and preallocate the response body buffer
            auto const& [first, last] = *range;
            if (first <= last) {
                task.response.body.reserve(last + 1U - first);
            }
            auto const str = fmt::format("{:d}-{:d}", first, last);
            (void)curl_easy_setopt(e, CURLOPT_RANGE, str.c_str());
        }

        // connections_for() counts a multiplexing host's tasks as sharing
        // connections. Without PIPEWAIT, tasks that start before a connection
        // to the host is up open connections of their own.
        if (forces_http1(task)) {
            (void)curl_easy_setopt(e, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        } else if (task.host->multiplexes && can_multiplex(task)) {
            (void)curl_easy_setopt(e, CURLOPT_PIPEWAIT, 1L);
            task.pipewait = true;
        }

        if (!curl_dont_limit_range_requests || !task.options().range) {
            (void)curl_easy_setopt(
                e,
                CURLOPT_MAXFILESIZE_LARGE,
                static_cast<curl_off_t>(std::min(
                    task.options().effective_max_file_size(),
                    static_cast<uint64_t>(std::numeric_limits<curl_off_t>::max()))));
        } else {
            // Rely on the write function to limit the size of range requests as a workaround for curl bug #14899.
        }

        return true;
    }

    [[nodiscard]] std::optional<uint64_t> paused_tasks_upkeep()
    {
        TR_ASSERT(std::this_thread::get_id() == curl_thread->get_id());

        auto& paused = paused_easy_handles;
        auto const now = tr_time_msec();

        // Unpause any tasks where the timeout has expired
        for (auto it = std::begin(paused); it != std::end(paused);) {
            auto const [easy, resume_at] = *it;
            if (resume_at < now) {
                // N.B. The paused handles map iterator *MUST* be erased before calling `curl_easy_pause`,
                // because `curl_easy_pause` may call the write callback synchronously, which might
                // try to insert this easy handle back into the paused handles map.
                it = paused.erase(it);
                curl_easy_pause(easy, CURLPAUSE_CONT);
            } else {
                ++it;
            }
        }

        if (std::empty(paused)) {
            return {};
        }

        // Return the number of milliseconds until the next paused task should be unpaused
        return std::ranges::min(paused | std::views::values) - now;
    }

    void remove_task(Task& task)
    {
        // Run the callback first. The default Mediator::run() invokes it on this
        // thread, where a fetch() or is_idle() under tasks_mutex_ would deadlock,
        // and is_idle() mustn't report the task done before its callback ran.
        task.done();

        auto* const host = task.host;
        TR_ASSERT(host != nullptr);
        uncount_task(task);
        if (auto& entry = task.waiting_deadline; entry) {
            waiting_deadlines_.erase(*entry);
            entry.reset();
        }
        --host->n_tasks;

        if (task.started()) {
            running_tasks_.erase(task.self);
        } else {
            host->waiting.erase(task.self);
            if (host->in_turns && (std::empty(host->waiting) || has_room(*host))) {
                host->pool->try_start = true;
            }
        }

        {
            auto const lock = std::unique_lock{ tasks_mutex_ };
            --n_unfinished_;
        }

        forget_if_unused(*host);
    }

    void timeout_task(Task& task)
    {
        task.response.status = 408; // request timed out
        task.response.did_timeout = true;
        remove_task(task);
    }

    template<typename Func>
    void for_each_unfinished(Func const& func)
    {
        for (auto& [route, pool] : pools_) {
            for (auto* const host : pool.turns) {
                for (auto it = std::begin(host->waiting); it != std::end(host->waiting);) {
                    func(*it++);
                }
            }
        }

        for (auto it = std::begin(running_tasks_); it != std::end(running_tasks_);) {
            func(*it++);
        }
    }

    // ends, as failed connections, the fetches shutdown needn't wait for
    void cancel_unfinished_at_shutdown()
    {
        for_each_unfinished([this](Task& task) {
            if (!task.options().finish_at_shutdown) {
                tr_logAddTrace(fmt::format("Cancelled fetch of '{}' at shutdown", task.options().url));
                task.set_error(CURLE_ABORTED_BY_CALLBACK);
                remove_task(task);
            }
        });
    }

    // Whether the binding has changed since the task's fetch(), which needn't finish on the old one.
    [[nodiscard]] bool is_outdated(Task const& task) const noexcept
    {
        return task.generation < applied_min_generation_ && !task.options().finish_at_shutdown;
    }

    // ends the task as a failed connection
    void cancel_outdated(Task& task)
    {
        tr_logAddTrace(fmt::format("Canceled fetch of '{}': the binding changed", task.options().url));
        task.set_error(CURLE_ABORTED_BY_CALLBACK);
        remove_task(task);
    }

    void cancel_all_outdated()
    {
        for_each_unfinished([this](Task& task) {
            if (is_outdated(task)) {
                cancel_outdated(task);
            }
        });
    }

    void timeout_all_at_deadline()
    {
        for_each_unfinished([this](Task& task) { timeout_task(task); });
    }

    void network_changed()
    {
        {
            auto const lock = std::unique_lock{ tasks_mutex_ };
            network_changed_ = true;
            wake_pending_.store(true, std::memory_order_release);
        }
        wake_curl_thread();
    }

    void binding_changed(uint64_t const generation)
    {
        {
            auto const lock = std::unique_lock{ tasks_mutex_ };
            if (min_generation_ == generation) {
                return;
            }
            min_generation_ = generation;
            wake_pending_.store(true, std::memory_order_release);
        }
        wake_curl_thread();
    }

    [[nodiscard]] bool push_multi(curl_helpers::Route const& route)
    {
        auto multi = curl_helpers::multi_unique_ptr{ curl_multi_init() };
        if (!multi) {
            return false;
        }
        (void)curl_multi_setopt(multi.get(), CURLMOPT_MAXCONNECTS, MaxCachedConnections);
        (void)curl_multi_setopt(multi.get(), CURLMOPT_MAX_TOTAL_CONNECTIONS, static_cast<long>(MaxTotalConnections));
        (void)curl_multi_setopt(multi.get(), CURLMOPT_MAX_HOST_CONNECTIONS, static_cast<long>(MaxHostConnections));
        (void)curl_multi_setopt(multi.get(), CURLMOPT_MAX_CONCURRENT_STREAMS, static_cast<long>(MaxStreamsPerConnection));

        auto const lock = std::unique_lock{ multi_pool_mutex_ };
        multi_pool_.emplace_back(std::move(multi), route);
        return true;
    }

    // Returns the non-retired multi for this route, making it if need be.
    [[nodiscard]] CURLM* multi_for(curl_helpers::Route const& route)
    {
        auto const iter = std::ranges::find_if(multi_pool_, [&route](auto const& node) {
            return !node.retired && node.route == route;
        });
        if (iter != std::end(multi_pool_)) {
            return iter->multi.get();
        }

        return push_multi(route) ? multi_pool_.back().multi.get() : nullptr;
    }

    // New tasks get new multis, so new connections, after a network change.
    // Started tasks finish in their old ones, which no longer count toward the limits.
    void retire_multis()
    {
        {
            auto const lock = std::unique_lock{ multi_pool_mutex_ };
            for (auto it = std::begin(multi_pool_); it != std::end(multi_pool_);) {
                if (it->n_running == 0) {
                    it = multi_pool_.erase(it);
                } else {
                    it->retired = true;
                    ++it;
                }
            }
        }

        for (auto& task : running_tasks_) {
            uncount_task(task);
        }
    }

    // ---

    // Tasks wait in their host's list, without an easy handle, until curl has
    // a connection for them. Hosts with tasks waiting take turns.

    // Like Curl_inet_pton: parses bare IPv4/IPv6 literals without brackets, %zone, or :port.
    [[nodiscard]] static std::optional<tr_address> parse_noproxy_ip(std::string_view const str)
    {
        if (str.starts_with('[') || str.contains('%') || std::ranges::count(str, ':') == 1) {
            return {};
        }
        return tr_address::from_string(str);
    }

    [[nodiscard]] static bool cidr_matches(tr_address const& host_addr, std::string_view const token)
    {
        auto const slash = token.find('/');
        if (slash == std::string_view::npos) {
            return parse_noproxy_ip(token) == host_addr;
        }

        auto const net = parse_noproxy_ip(token.substr(0, slash));
        auto rem = std::string_view{};
        auto const parsed_bits = tr_num_parse<unsigned>(token.substr(slash + 1U), &rem);
        auto const max_bits = host_addr.is_ipv4() ? 32U : 128U;
        if (!net || net->type != host_addr.type || !parsed_bits || !std::empty(rem) || *parsed_bits > max_bits) {
            return false;
        }
        auto const bits = *parsed_bits == 0U ? max_bits : *parsed_bits;

        auto host_bytes = std::array<std::byte, 16>{};
        auto net_bytes = std::array<std::byte, 16>{};
        host_addr.to_compact(std::begin(host_bytes));
        net->to_compact(std::begin(net_bytes));

        auto const full_bytes = bits / 8U;
        if (!std::equal(std::begin(host_bytes), std::begin(host_bytes) + full_bytes, std::begin(net_bytes))) {
            return false;
        }

        if (auto const rem_bits = bits % 8U; rem_bits != 0U) {
            auto const mask = std::byte{ static_cast<uint8_t>(0xFFU << (8U - rem_bits)) };
            return (host_bytes[full_bytes] & mask) == (net_bytes[full_bytes] & mask);
        }

        return true;
    }

    // Matches curl's no_proxy / NO_PROXY check against a target host.
    [[nodiscard]] bool bypasses_proxy(std::string_view host) const
    {
        if (!env_no_proxy || std::empty(*env_no_proxy)) {
            return false;
        }
        if (*env_no_proxy == "*"sv) {
            return true;
        }

        if (host.starts_with('[') && host.ends_with(']')) {
            host.remove_prefix(1U);
            host.remove_suffix(1U);
        }

        auto const host_addr = parse_noproxy_ip(host);
        if (!host_addr && host.ends_with('.')) {
            host.remove_suffix(1U);
        }
        if (std::empty(host)) {
            return false;
        }

        auto const host_lower = host_addr ? std::string{} : tr_strlower(host);

        static auto constexpr Spaces = " \t"sv;
        static auto constexpr Delims = ", \t"sv;
        auto remain = std::string_view{ *env_no_proxy };
        while (!std::empty(remain)) {
            auto const start = remain.find_first_not_of(Spaces);
            if (start == std::string_view::npos) {
                break;
            }
            remain.remove_prefix(start);
            if (remain.starts_with(',')) {
                remain.remove_prefix(1U);
                continue;
            }

            auto const end = remain.find_first_of(Delims);
            auto token = remain.substr(0U, end);
            remain = end == std::string_view::npos ? std::string_view{} : remain.substr(end);

            if (host_addr) {
                if (cidr_matches(*host_addr, token)) {
                    return true;
                }
            } else {
                if (token.ends_with('.')) {
                    token.remove_suffix(1U);
                }
                if (token.starts_with('.')) {
                    token.remove_prefix(1U);
                }
                if (!std::empty(token)) {
                    auto const tok = tr_strlower(token);
                    if (host_lower == tok ||
                        (std::size(host_lower) > std::size(tok) && host_lower.ends_with(tok) &&
                         host_lower[std::size(host_lower) - std::size(tok) - 1U] == '.')) {
                        return true;
                    }
                }
            }

            auto const next = remain.find_first_not_of(Spaces);
            if (next == std::string_view::npos || remain[next] != ',') {
                break;
            }
            remain.remove_prefix(next + 1U);
        }

        return false;
    }

    // When CURLOPT_PROXY is unset, curl checks <scheme>_proxy (ignoring
    // uppercase HTTP_PROXY on POSIX for httpoxy), then all_proxy / ALL_PROXY.
    [[nodiscard]] std::string const* candidate_proxy(
        std::string_view const scheme,
        std::optional<std::string> const& configured_proxy) const noexcept
    {
        if (configured_proxy) {
            return std::empty(*configured_proxy) ? nullptr : &*configured_proxy;
        }
        if (scheme == "http"sv && env_http_proxy) {
            return &*env_http_proxy;
        }
        if (scheme == "ftp"sv && env_ftp_proxy) {
            return &*env_ftp_proxy;
        }
        if (env_all_proxy) {
            return &*env_all_proxy;
        }
        return nullptr;
    }

    // Returns the proxy's canonical host:port key if curl treats it as an HTTP/HTTPS proxy.
    [[nodiscard]] static std::optional<std::string> http_proxy_host_key(char const* const proxy)
    {
        auto const parsed = curl_helpers::parse_url(proxy, CURLU_NON_SUPPORT_SCHEME | CURLU_GUESS_SCHEME);
        if (!parsed) {
            return {};
        }

        auto const scheme = curl_helpers::get_url_part(parsed, CURLUPART_SCHEME);
        auto const host = curl_helpers::get_url_part(parsed, CURLUPART_HOST);
        if (!scheme || !host) {
            return {};
        }

        auto const scheme_sv = std::string_view{ scheme.get() };
        if (scheme_sv != "http"sv && scheme_sv != "https"sv) {
            return {};
        }

        auto const port = curl_helpers::get_url_part(parsed, CURLUPART_PORT);
        auto port_sv = scheme_sv == "https"sv ? "443"sv : "1080"sv;
        if (port) {
            port_sv = port.get();
        }
        return fmt::format("{:s}:{:s}", tr_strlower(host.get()), port_sv);
    }

    // Fetches with the same key share curl's per-host connection limit.
    [[nodiscard]] std::pair<std::string, bool> host_key(Task const& task) const
    {
        auto const& options = task.options();
        if (auto const parsed = curl_helpers::parse_url(options.url.c_str(), CURLU_GUESS_SCHEME); parsed) {
            auto const scheme = curl_helpers::get_url_part(parsed, CURLUPART_SCHEME);
            auto const host = curl_helpers::get_url_part(parsed, CURLUPART_HOST);
            auto const port = curl_helpers::get_url_part(parsed, CURLUPART_PORT, CURLU_DEFAULT_PORT);
            if (scheme && host && port) {
                auto const scheme_sv = std::string_view{ scheme.get() };
                auto const host_sv = std::string_view{ host.get() };

                // curl tunnels https through an HTTP proxy and bypasses proxies on
                // Unix sockets, but sends other http and ftp fetches to the proxy itself
                if (!task.route.unix_socket_path && (scheme_sv == "http"sv || scheme_sv == "ftp"sv)) {
                    if (auto const* const proxy = candidate_proxy(scheme_sv, task.route.proxy_url);
                        proxy != nullptr && !bypasses_proxy(host_sv)) {
                        if (auto key = http_proxy_host_key(proxy->c_str()); key) {
                            return { std::move(*key), false };
                        }
                    }
                }

                return { fmt::format("{:s}:{:s}", tr_strlower(host_sv), port.get()), scheme_sv == "https"sv };
            }
        }

        // URLs that CURLU rejects fail before connecting; give each its own
        // host so it never waits behind another server's connections.
        return { options.url, false };
    }

    [[nodiscard]] bool forces_http1(Task const& task) const noexcept
    {
        return curl_avoid_http2 || (curl_avoid_http2_uploads && task.options().body.has_value());
    }

    // curl's default CURL_HTTP_VERSION_2TLS negotiates HTTP/2 only over HTTPS.
    [[nodiscard]] bool can_multiplex(Task const& task) const noexcept
    {
        return task.is_https && !forces_http1(task);
    }

    [[nodiscard]] static constexpr size_t ip_proto_index(Task const& task) noexcept
    {
        auto const idx = static_cast<size_t>(std::to_underlying(task.options().ip_proto));
        TR_ASSERT(idx < NumIpProtocols);
        return idx;
    }

    [[nodiscard]] Host& assign_host(Task& task)
    {
        auto [key, is_https] = host_key(task);
        task.is_https = is_https;
        auto& pool = pools_[task.route];
        auto const [iter, inserted] = pool.hosts.try_emplace(std::move(key));
        if (inserted) {
            iter->second.pool = &pool;
            iter->second.key = iter->first;
            iter->second.multiplexes = multiplexing_hosts_.get(iter->first) != nullptr;
        }
        task.host = &iter->second;
        ++task.host->n_tasks;
        return iter->second;
    }

    void forget_if_unused(Host const& host)
    {
        if (host.n_tasks == 0U && !host.in_turns) {
            auto& hosts = host.pool->hosts;
            auto node = hosts.extract(hosts.find(host.key));
            if (node.mapped().multiplexes) {
                (void)multiplexing_hosts_.add(std::move(node.key()), true);
            }
        }
    }

    // Tasks started without CURLOPT_PIPEWAIT each opened a connection of their
    // own, and CURL_IPRESOLVE_V4 and CURL_IPRESOLVE_V6 handles never share a
    // connection.
    [[nodiscard]] static constexpr size_t needed_connections(
        bool const multiplexes,
        size_t const n_solo,
        std::array<size_t, NumIpProtocols> const& n_piped) noexcept
    {
        auto n = n_solo;
        for (auto const streams : n_piped) {
            n += multiplexes ? (streams + MaxStreamsPerConnection - 1U) / MaxStreamsPerConnection : streams;
        }
        return n;
    }

    // Never more than curl's per-host limit: a host that stops multiplexing
    // can have more tasks started than that.
    [[nodiscard]] static constexpr size_t connections_for(
        bool const multiplexes,
        size_t const n_solo,
        std::array<size_t, NumIpProtocols> const& n_piped) noexcept
    {
        return std::min(needed_connections(multiplexes, n_solo, n_piped), MaxHostConnections);
    }

    [[nodiscard]] bool has_room(Host const& host) const noexcept
    {
        TR_ASSERT(!std::empty(host.waiting));
        auto const& next = host.waiting.front();
        auto n_solo = host.n_solo;
        auto n_piped = host.n_piped;
        if (host.multiplexes && can_multiplex(next)) {
            ++n_piped[ip_proto_index(next)];
        } else {
            ++n_solo;
        }

        auto const needed = needed_connections(host.multiplexes, n_solo, n_piped);
        // needed == host.n_connections when the task shares an existing connection
        return needed <= MaxHostConnections && host.pool->n_connections + (needed - host.n_connections) <= MaxTotalConnections;
    }

    static void update_connections(Host& host) noexcept
    {
        auto const n_connections = connections_for(host.multiplexes, host.n_solo, host.n_piped);
        host.pool->n_connections = host.pool->n_connections - host.n_connections + n_connections;
        host.n_connections = n_connections;
    }

    static void count_task(Task& task) noexcept
    {
        TR_ASSERT(!task.counted);
        auto& host = *task.host;
        task.counted = true;
        if (task.pipewait) {
            ++host.n_piped[ip_proto_index(task)];
        } else {
            ++host.n_solo;
        }
        update_connections(host);
    }

    static void uncount_task(Task& task) noexcept
    {
        if (!std::exchange(task.counted, false)) {
            return;
        }

        auto& host = *task.host;
        if (task.pipewait) {
            --host.n_piped[ip_proto_index(task)];
        } else {
            --host.n_solo;
        }
        host.pool->try_start = true;
        update_connections(host);
    }

    void set_multiplexes(Host& host, bool const multiplexes)
    {
        if (host.multiplexes == multiplexes) {
            return;
        }

        if (multiplexes) {
            (void)multiplexing_hosts_.add(std::string{ host.key }, true);
        } else {
            (void)multiplexing_hosts_.erase(std::string{ host.key });
        }

        host.multiplexes = multiplexes;
        host.pool->try_start = true;
        update_connections(host);
    }

    // Moves tasks from queued_tasks_ to their hosts' waiting lists.
    void add_waiting(std::list<Task>& tasks, Clock::time_point const now)
    {
        while (!std::empty(tasks)) {
            auto& task = tasks.front();
            latest_route_ = task.route;
            auto& host = assign_host(task);
            auto& pool = *host.pool;

            // the wait for a connection counts toward the timeout
            if (auto const secs = task.options().timeout_secs; secs > 0s) {
                auto const timeout = secs > std::chrono::duration_cast<std::chrono::seconds>(MaxTimeoutMs) ?
                    MaxTimeoutMs :
                    std::chrono::duration_cast<std::chrono::milliseconds>(secs);
                task.waiting_deadline = waiting_deadlines_.emplace(now + timeout, &task);
            }

            host.waiting.splice(std::end(host.waiting), tasks, task.self);
            if (!std::exchange(host.in_turns, true)) {
                pool.turns.push_back(&host);
            }

            // a host without room waits until room is freed, which sets try_start
            if (has_room(host)) {
                pool.try_start = true;
            }
        }
    }

    // ends, as curl would, the waiting tasks whose timeout has come
    void expire_waiting(Clock::time_point const now)
    {
        while (!std::empty(waiting_deadlines_)) {
            auto const [deadline, task] = *std::begin(waiting_deadlines_);
            if (now < deadline) {
                break;
            }

            task->set_error(CURLE_OPERATION_TIMEDOUT);
            task->response.did_timeout = true;
            remove_task(*task);
        }
    }

    // gives a waiting task its easy handle and adds it to a multi
    void start_task(Task& task, Clock::time_point const now)
    {
        // fetch() read the binding before it changed, but queued the task after
        if (is_outdated(task)) {
            cancel_outdated(task);
            return;
        }

        // A deliberate "bind to nothing" setting is refused before curl sees the
        // request. It fails here, not in fetch(): a webseed records its request
        // only after fetch() returns, so the callback must not run before that.
        if (is_blocked(task.route)) {
            tr_logAddTrace(fmt::format("Refusing fetch of '{}': interface binding is 'blocked'", task.options().url));
            task.response.errmsg = "fetch refused: interface binding is 'blocked'";
            remove_task(task);
            return;
        }

        auto timeout = 0ms; // none
        if (auto& entry = task.waiting_deadline; entry) {
            // never 0, which curl reads as none
            timeout = std::max(1ms, std::chrono::ceil<std::chrono::milliseconds>((*entry)->first - now));
            waiting_deadlines_.erase(*entry);
            entry.reset();
        }

        auto* const multi = initEasy(task, timeout) ? multi_for(task.route) : nullptr;
        if (multi == nullptr) {
            task.set_error(CURLE_OUT_OF_MEMORY);
            remove_task(task);
            return;
        }

        if (auto const status = task.set_multi(multi); status != CURLM_OK) {
            task.response.errmsg = fmt::format(
                "curl multi error: {} ({})",
                curl_multi_strerror(status),
                std::to_underlying(status));
            remove_task(task);
            return;
        }

        auto& host = *task.host;
        count_task(task);

        running_tasks_.splice(std::end(running_tasks_), host.waiting, task.self);
    }

    // starts waiting tasks in one pool while there's room, one per host per turn
    void start_waiting(Pool& pool, Clock::time_point const now)
    {
        if (!std::exchange(pool.try_start, false)) {
            return;
        }

        // Starting tasks only uses up room, so a host without room
        // gets none back before this returns.
        pool.blocked.clear();
        while (!std::empty(pool.turns)) {
            auto* const host = pool.turns.front();
            pool.turns.pop_front();

            if (std::empty(host->waiting)) {
                host->in_turns = false;
                forget_if_unused(*host);
            } else if (has_room(*host)) {
                start_task(host->waiting.front(), now);
                if (std::empty(host->waiting)) {
                    host->in_turns = false;
                    forget_if_unused(*host);
                } else {
                    pool.turns.push_back(host);
                }
            } else {
                pool.blocked.push_back(host);
            }
        }
        std::swap(pool.turns, pool.blocked);
    }

    void start_waiting(Clock::time_point const now)
    {
        for (auto it = std::begin(pools_); it != std::end(pools_);) {
            auto& pool = it->second;
            start_waiting(pool, now);
            if (std::empty(pool.hosts)) {
                TR_ASSERT(std::empty(pool.turns));
                TR_ASSERT(pool.n_connections == 0U);
                it = pools_.erase(it);
            } else {
                ++it;
            }
        }
    }

    [[nodiscard]] bool has_runnable_waiting() const noexcept
    {
        return std::ranges::any_of(pools_, [](auto const& entry) {
            auto const& pool = entry.second;
            return pool.try_start && !std::empty(pool.turns);
        });
    }

    // removes the tasks that curl has finished
    void remove_done_tasks(CURLM* const multi)
    {
        CURLMsg const* msg = nullptr;
        auto unused = int{};
        while ((msg = curl_multi_info_read(multi, &unused)) != nullptr) {
            if (auto* const e = msg->easy_handle; msg->msg == CURLMSG_DONE && e != nullptr) {
                Task* task = nullptr;
                curl_easy_getinfo(e, CURLINFO_PRIVATE, &task);

                if (msg->data.result != CURLE_OK) {
                    task->set_error(msg->data.result);
                }

                auto req_bytes_sent = long{};
                auto http_version = long{};
                auto n_redirects = long{};
                char* primary_ip = nullptr; // NOLINT(misc-const-correctness)
                curl_easy_getinfo(e, CURLINFO_REQUEST_SIZE, &req_bytes_sent);
                curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &task->response.status);
                curl_easy_getinfo(e, CURLINFO_PRIMARY_IP, &primary_ip);
                curl_easy_getinfo(e, CURLINFO_HTTP_VERSION, &http_version);
                curl_easy_getinfo(e, CURLINFO_REDIRECT_COUNT, &n_redirects);
                task->response.did_connect = task->response.status > 0 || req_bytes_sent > 0;
                task->response.did_timeout = msg->data.result == CURLE_OPERATION_TIMEDOUT;
                task->response.primary_ip = primary_ip;
                // the version is 0 if there was no response, and is
                // another host's if a redirect was followed
                if (http_version != 0 && n_redirects == 0 && can_multiplex(*task)) {
                    set_multiplexes(*task->host, http_version >= CURL_HTTP_VERSION_2_0);
                }
                remove_task(*task);
            }
        }
    }

    [[nodiscard]] bool has_waiting_for(curl_helpers::Route const& route) const noexcept
    {
        auto const iter = pools_.find(route);
        return iter != std::end(pools_) && !std::empty(iter->second.turns);
    }

    // advances all multis, removes finished tasks, and destroys drained unused multis
    void step_multis()
    {
        for (auto it = std::begin(multi_pool_); it != std::end(multi_pool_);) {
            auto* const multi = it->multi.get();
            auto const status = curl_multi_perform(multi, &it->n_running);

            remove_done_tasks(multi);

            // Keep a non-retired multi for the latest route or one with tasks
            // still waiting so fetches reuse its cached connections; destroy any other idle multi.
            auto const keep_cached = !it->retired && (it->route == latest_route_ || has_waiting_for(it->route));
            if (status == CURLM_OK && it->n_running == 0 && !keep_cached) {
                auto const lock = std::unique_lock{ multi_pool_mutex_ };
                it = multi_pool_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // the thread started by Impl.curl_thread runs this function
    void curlThreadFunc()
    {
        auto new_tasks = std::list<Task>{};

        for (;;) {
            auto drained_all = false;
            auto network_changed = false;
            auto binding_changed = false;
            if (auto lock = std::unique_lock{ tasks_mutex_ }; lock.owns_lock()) {
                // sleep until there's something to do.
                // NB: a pending shutdown must stop the wait; if it prolonged
                // it instead, the loop could sleep through its exit condition.
                // So must anything else that sets wake_pending_: fetch() doesn't
                // wake this thread while it is set, and only the code below clears it.
                auto const stop_waiting = [this, &lock] {
                    return !is_idle(lock) || network_changed_ || min_generation_ != applied_min_generation_ ||
                        deadline_exists();
                };
                queued_tasks_cv_.wait(lock, stop_waiting);

                if (deadline_exists() && is_idle(lock)) {
                    break;
                }

                // fetch() takes no new tasks once the deadline exists,
                // so with it, this takes the last of them
                wake_pending_.store(false, std::memory_order_relaxed);
                n_unfinished_ += std::size(queued_tasks_);
                new_tasks.splice(std::end(new_tasks), queued_tasks_);
                drained_all = deadline_exists();
                network_changed = std::exchange(network_changed_, false);
                binding_changed = std::exchange(applied_min_generation_, min_generation_) != min_generation_;
            }

            if (network_changed) {
                retire_multis();
            }

            auto const now = mediator.now();
            add_waiting(new_tasks, now);

            // before any of them starts
            if (binding_changed) {
                cancel_all_outdated();
            }
            if (!cancelled_unfinished_ && deadline_exists()) {
                cancel_unfinished_at_shutdown();
                cancelled_unfinished_ = drained_all;
            }

            if (deadline_reached()) {
                timeout_all_at_deadline();
            }

            expire_waiting(now);
            start_waiting(now);

            if (std::empty(running_tasks_)) {
                // with nothing running, every waiting task had room to start
                TR_ASSERT(n_unfinished_ == 0U);
                continue;
            }

            auto const next_unpause_ms = paused_tasks_upkeep();
            step_multis();

            // Don't wait if nothing is running, if removed tasks left room for
            // waiting ones, or if another thread woke us while multis were changing.
            if (std::empty(running_tasks_) || std::empty(multi_pool_) || has_runnable_waiting() ||
                wake_pending_.load(std::memory_order_acquire)) {
                continue;
            }

            // Wake up once per second, when the next task is due to unpause,
            // when the next waiting task times out, or at the shutdown deadline.
            static auto constexpr DefaultTimeout = 1000ms;
            auto timeout = DefaultTimeout;
            if (next_unpause_ms && std::cmp_less(*next_unpause_ms, timeout.count())) {
                timeout = std::chrono::milliseconds{ *next_unpause_ms };
            }
            auto const poll_now = mediator.now();
            if (!std::empty(waiting_deadlines_)) {
                auto const rem = std::max(Clock::duration{}, std::begin(waiting_deadlines_)->first - poll_now);
                if (rem < timeout) {
                    timeout = std::chrono::ceil<std::chrono::milliseconds>(rem);
                }
            }
            if (auto const dl_ns = deadline_ns(); dl_ns != NoDeadline) {
                auto const now_ns = to_ns(poll_now);
                auto const rem = std::chrono::nanoseconds{ dl_ns <= now_ns ? std::chrono::nanoseconds::rep{ 0 } :
                                                                             dl_ns - now_ns };
                if (rem < timeout) {
                    timeout = std::chrono::ceil<std::chrono::milliseconds>(rem);
                }
            }
            auto const timeout_ms = static_cast<int>(timeout.count());

            // curl_multi_poll() watches a single multi handle. Prefer the active
            // multi for the latest route, then any other active multi, so
            // neither a stalled old route nor an idle cached multi sleeps through traffic.
            auto blocking_it = std::prev(std::end(multi_pool_));
            for (auto it = std::begin(multi_pool_); it != std::end(multi_pool_); ++it) {
                if (it->n_running > 0) {
                    blocking_it = it;
                    if (!it->retired && it->route == latest_route_) {
                        break;
                    }
                }
            }

            auto numfds = int{};
            for (auto it = std::begin(multi_pool_); it != std::end(multi_pool_); ++it) {
                if (it != blocking_it && curl_multi_poll(it->multi.get(), nullptr, 0, 0, &numfds) == CURLM_OK && numfds > 0) {
                    break;
                }
            }
            curl_multi_poll(blocking_it->multi.get(), nullptr, 0, numfds > 0 ? 0 : timeout_ms, &numfds);
        }
    }

    // What one binding's fetches share, whatever their proxy.
    // TLS sessions and cookies stay with their binding, so servers such as webseeds
    // and the IP query service can't use them to link the addresses of two bindings.
    // Trackers still can, by the announce key and peer ID.
    // Declared before the multis, so their cached connections are cleaned up first.
    std::map<std::pair<BindAddresses, std::optional<std::string>>, curl_helpers::shared_unique_ptr> shares_;

    small::vector<curl_helpers::MultiPoolNode, 2U> multi_pool_;
    std::atomic<bool> wake_pending_{ false };
    bool network_changed_ = false;

    // Only the curl thread modifies multi_pool_, all other threads read it. We only need
    // to lock exclusively for writes in the curl thread and reads from any other thread,
    // but we don't need any locks for reads in the curl thread.
    mutable std::mutex multi_pool_mutex_;

    mutable std::mutex tasks_mutex_;
    std::condition_variable queued_tasks_cv_;
    std::list<Task> queued_tasks_; // from fetch(), not yet seen by the web thread

    // The oldest binding generation whose fetches may still run. Guarded by tasks_mutex_.
    uint64_t min_generation_ = 0U;

    // The tasks the web thread has taken and not yet removed. Only the web
    // thread changes it, and only under tasks_mutex_, so that is_idle() can read it.
    size_t n_unfinished_ = 0;

    // The rest are the web thread's.

    std::list<Task> running_tasks_; // started: they have easy handles
    tr_lru_cache<std::string, bool, MaxTotalConnections> multiplexing_hosts_;
    curl_helpers::Route latest_route_;
    std::map<curl_helpers::Route, Pool> pools_;
    Deadlines waiting_deadlines_;
    bool cancelled_unfinished_ = false;
    uint64_t applied_min_generation_ = 0U; // the min_generation_ whose older fetches have been canceled

    // Returns the share for this route's binding, making it if need be, or nullptr on failure.
    [[nodiscard]] CURLSH* share_for(curl_helpers::Route const& route)
    {
        auto key = std::pair{ route.bind_addresses, route.bind_interface };
        if (auto const iter = shares_.find(key); iter != std::end(shares_)) {
            return iter->second.get();
        }

        // A bind address can change often, e.g. with IPv6 privacy addresses,
        // so drop the shares of bindings that have no multi left.
        std::erase_if(shares_, [this](auto const& entry) {
            return std::ranges::none_of(multi_pool_, [&entry](auto const& node) {
                return node.route.bind_addresses == entry.first.first && node.route.bind_interface == entry.first.second;
            });
        });

        auto share = make_share();
        return share ? shares_.emplace(std::move(key), std::move(share)).first->second.get() : nullptr;
    }

    [[nodiscard]] static curl_helpers::shared_unique_ptr make_share()
    {
        // Do *not* share HSTS cache
        // https://github.com/transmission/transmission/issues/5199

        // Each multi owns its connection cache to isolate different routes.

        auto share = curl_helpers::shared_unique_ptr{ curl_share_init() };
        if (auto* const sh = share.get(); sh != nullptr) {
            curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
            curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
            curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
            curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_PSL);
        }
        return share;
    }

    std::map<CURL*, uint64_t /*tr_time_msec()*/> paused_easy_handles;
};

std::optional<std::string_view> tr_web_fetch_response::header(std::string_view const name) const
{
    if (auto const iter = headers.find(tr_strlower(name)); iter != std::end(headers)) {
        return iter->second;
    }

    return std::nullopt;
}

tr_web::tr_web(Mediator& mediator)
    : impl_{ std::make_unique<Impl>(mediator) }
{
}

// ~Impl() itself starts an immediate shutdown before joining the curl
// thread, so there's nothing to do here beyond destroying the members
tr_web::~tr_web() = default;

std::unique_ptr<tr_web> tr_web::create(Mediator& mediator)
{
    return std::unique_ptr<tr_web>(new tr_web(mediator));
}

void tr_web::fetch(FetchOptions&& options)
{
    impl_->fetch(std::move(options));
}

void tr_web::startShutdown(std::chrono::milliseconds deadline)
{
    impl_->startShutdown(deadline);
}

void tr_web::stop()
{
    impl_->stop();
}

void tr_web::network_changed()
{
    impl_->network_changed();
}

void tr_web::binding_changed(uint64_t const generation)
{
    impl_->binding_changed(generation);
}

bool tr_web::is_idle() const
{
    return impl_->is_idle();
}
