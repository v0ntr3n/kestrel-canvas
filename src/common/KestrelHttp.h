#pragma once
// Header-only C++20 libcurl initialization/TLS helper, dead-staging endpoint rewriter, and thread-safe MainThreadEventQueue<T>.

#include "common/KestrelBinaryReader.h"
#include "common/KestrelUtf8.h"

#include <array>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#if __has_include(<curl/curl.h>)
#include <curl/curl.h>
#define GCLIENT_HTTP_HAS_CURL 1
#else
#define GCLIENT_HTTP_HAS_CURL 0
#endif

namespace gclient::http {

template <typename Event>
class MainThreadEventQueue {
public:
    void push(Event ev) {
        std::lock_guard<std::mutex> lk(mu_);
        items_.push_back(std::move(ev));
    }

    void drain(std::vector<Event>& out) {
        std::lock_guard<std::mutex> lk(mu_);
        if (items_.empty()) return;
        if (out.empty()) {
            out.swap(items_);
        } else {
            out.insert(out.end(), std::make_move_iterator(items_.begin()), std::make_move_iterator(items_.end()));
            items_.clear();
        }
    }

    template <typename Fn>
    size_t drainForEach(Fn&& fn) {
        std::vector<Event> batch;
        drain(batch);
        for (auto& ev : batch) {
            fn(std::move(ev));
        }
        return batch.size();
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        items_.clear();
    }

    bool empty() const {
        std::lock_guard<std::mutex> lk(mu_);
        return items_.empty();
    }

private:
    mutable std::mutex mu_;
    std::vector<Event> items_;
};

struct EndpointRewritePolicy {
    static constexpr std::array<std::string_view, 8> kLegacyStagingHosts = {
        "mapi.omg3q.zing.vn",
        "login.omg3q.zing.vn",
        "dir.omg3q.zing.vn",
        "update.omg3q.zing.vn",
        "cdn.omg3q.zing.vn",
        "192.168.1.240",
        "10.0.0.240",
        "staging.babeltime.com"
    };

    static inline bool isLegacyDeadHost(std::string_view host) noexcept {
        for (auto h : kLegacyStagingHosts) {
            if (gclient::common::equalsAsciiCI(host, h)) return true;
        }
        return gclient::common::endsWithAsciiCI(host, ".omg3q.zing.vn");
    }

    static inline std::string extractUrlHost(std::string_view url, size_t* hostStart = nullptr, size_t* hostEnd = nullptr) {
        size_t p = url.find("://");
        size_t s = (p == std::string_view::npos) ? 0 : (p + 3);
        size_t slash = url.find_first_of("/?#", s);
        size_t end = (slash == std::string_view::npos) ? url.size() : slash;
        if (hostStart) *hostStart = s;
        if (hostEnd) *hostEnd = end;
        std::string_view auth = url.substr(s, end - s);
        if (size_t at = auth.rfind('@'); at != std::string_view::npos) {
            s += at + 1;
            auth = url.substr(s, end - s);
        }
        size_t hEnd = end;
        if (!auth.empty() && auth.front() == '[') {
            size_t closeBracket = auth.find(']');
            if (closeBracket != std::string_view::npos) {
                hEnd = s + closeBracket + 1;
            }
        } else {
            size_t colon = auth.find(':');
            if (colon != std::string_view::npos) {
                hEnd = s + colon;
            }
        }
        return gclient::common::toLowerAscii(url.substr(s, hEnd - s));
    }

    static inline bool isIpv4LoopbackHost(std::string_view host) noexcept {
        return gclient::common::equalsAsciiCI(host, "127.0.0.1") ||
               gclient::common::equalsAsciiCI(host, "localhost");
    }

    static inline bool isLoopbackHost(std::string_view host) noexcept {
        return isIpv4LoopbackHost(host) ||
               gclient::common::equalsAsciiCI(host, "[::1]") ||
               gclient::common::equalsAsciiCI(host, "::1");
    }

    static inline bool isLoopbackUrl(std::string_view url) {
        if (url.empty()) return false;
        return isLoopbackHost(extractUrlHost(url));
    }

    static inline bool isIpv4LoopbackUrl(std::string_view url) {
        if (url.empty()) return false;
        return isIpv4LoopbackHost(extractUrlHost(url));
    }

    static inline std::string rewriteToBase(std::string_view url, std::string_view overrideBase) {
        if (overrideBase.empty() || url.empty()) return std::string(url);
        size_t hs = 0, he = 0;
        const std::string host = extractUrlHost(url, &hs, &he);
        if (!isLegacyDeadHost(host)) return std::string(url);
        std::string base(gclient::common::trimAscii(overrideBase));
        while (!base.empty() && base.back() == '/') base.pop_back();
        return base + std::string(url.substr(he));
    }
};

#if GCLIENT_HTTP_HAS_CURL
inline void ensureCurlGlobalInit() {
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

inline void configureCurlTlsAndTimeouts(
    CURL* curl,
    long connectTimeoutMs = 5000,
    long totalTimeoutMs = 15000,
    bool verifyPeer = true,
    const std::string& caBundle = {},
    std::string_view url = {})
{
    if (!curl) return;
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connectTimeoutMs);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, totalTimeoutMs);
    if (!url.empty()) {
        const std::string host = EndpointRewritePolicy::extractUrlHost(url);
        if (EndpointRewritePolicy::isLoopbackHost(host)) {
            curl_easy_setopt(curl, CURLOPT_NOPROXY, "127.0.0.1,localhost,::1");
            if (EndpointRewritePolicy::isIpv4LoopbackHost(host)) {
                curl_easy_setopt(curl, CURLOPT_IPRESOLVE, static_cast<long>(CURL_IPRESOLVE_V4));
            }
        }
    }
#ifdef CURLSSLOPT_NATIVE_CA
    curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_NATIVE_CA));
#endif
    if (!verifyPeer) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    } else {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        if (!caBundle.empty()) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, caBundle.c_str());
        }
    }
}

struct SimpleHttpResponse {
    long statusCode = 0;
    CURLcode curlCode = CURLE_OK;
    std::string body;
    std::string headers;
    std::string error;
    bool ok() const noexcept { return error.empty() && statusCode >= 200 && statusCode < 300; }
};

namespace detail {
inline size_t appendWriteCb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t total = size * nmemb;
    if (userdata && ptr && total > 0) {
        static_cast<std::string*>(userdata)->append(ptr, total);
    }
    return total;
}

inline std::mutex& cookieShareMutex() {
    static std::mutex s_mtx;
    return s_mtx;
}

inline std::mutex& cookieFileMutex() {
    static std::mutex s_mtx;
    return s_mtx;
}

inline std::unordered_set<std::string>& loadedCookieJarPaths() {
    static std::unordered_set<std::string> s_loaded;
    return s_loaded;
}

inline void curlShareLockCb(CURL*, curl_lock_data, curl_lock_access, void*) {
    cookieShareMutex().lock();
}

inline void curlShareUnlockCb(CURL*, curl_lock_data, void*) {
    cookieShareMutex().unlock();
}
} // namespace detail

inline CURLSH* sharedCookieJarHandle() {
    ensureCurlGlobalInit();
    static CURLSH* s_share = []() -> CURLSH* {
        CURLSH* sh = curl_share_init();
        if (sh) {
            curl_share_setopt(sh, CURLSHOPT_LOCKFUNC, &detail::curlShareLockCb);
            curl_share_setopt(sh, CURLSHOPT_UNLOCKFUNC, &detail::curlShareUnlockCb);
            curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
        }
        return sh;
    }();
    return s_share;
}

inline void clearSharedCookies(const std::string& cookieJarPathToRemove = {}) {
    ensureCurlGlobalInit();
    std::lock_guard<std::mutex> fileLk(detail::cookieFileMutex());
    detail::loadedCookieJarPaths().clear();
    if (!cookieJarPathToRemove.empty()) {
        std::error_code ec;
        std::filesystem::remove(gclient::utf8::utf8ToFsPath(cookieJarPathToRemove), ec);
    }
    if (CURL* c = curl_easy_init()) {
        if (CURLSH* sh = sharedCookieJarHandle()) {
            curl_easy_setopt(c, CURLOPT_SHARE, sh);
        }
        curl_easy_setopt(c, CURLOPT_COOKIELIST, "ALL");
        curl_easy_cleanup(c);
    }
}

inline void attachSharedCookieEngine(CURL* curl, const std::string& cookieJarPath = {}) {
    if (!curl) return;
    if (CURLSH* sh = sharedCookieJarHandle()) {
        curl_easy_setopt(curl, CURLOPT_SHARE, sh);
    }
    if (!cookieJarPath.empty()) {
        bool loadJarFileOnce = false;
        {
            std::lock_guard<std::mutex> fileLk(detail::cookieFileMutex());
            std::error_code ec;
            const auto parent = gclient::utf8::utf8ToFsPath(cookieJarPath).parent_path();
            if (!parent.empty()) std::filesystem::create_directories(parent, ec);
            auto& loaded = detail::loadedCookieJarPaths();
            if (loaded.find(cookieJarPath) == loaded.end()) {
                loadJarFileOnce = true;
                loaded.insert(cookieJarPath);
            }
        }
        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, loadJarFileOnce ? cookieJarPath.c_str() : "");
        curl_easy_setopt(curl, CURLOPT_COOKIEJAR, cookieJarPath.c_str());
    } else {
        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
    }
}

inline SimpleHttpResponse performCurlRequest(
    const std::string& url,
    const std::string* postBody = nullptr,
    const std::string& cookieJarPath = {},
    long connectTimeoutMs = 5000,
    long totalTimeoutMs = 15000,
    bool verifyPeer = true,
    const std::string& caBundle = {})
{
    ensureCurlGlobalInit();
    SimpleHttpResponse res;
    CURL* curl = curl_easy_init();
    if (!curl) {
        res.curlCode = CURLE_OUT_OF_MEMORY;
        res.error = "curl_easy_init failed";
        return res;
    }
    configureCurlTlsAndTimeouts(curl, connectTimeoutMs, totalTimeoutMs, verifyPeer, caBundle, url);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &detail::appendWriteCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &res.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &detail::appendWriteCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &res.headers);
    attachSharedCookieEngine(curl, cookieJarPath);
    if (postBody) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, postBody->data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(postBody->size()));
    }
    char errBuf[CURL_ERROR_SIZE] = {};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errBuf);
    CURLcode code = curl_easy_perform(curl);
    res.curlCode = code;
    if (code != CURLE_OK) {
        res.error = (errBuf[0] != '\0') ? std::string(errBuf) : std::string(curl_easy_strerror(code));
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res.statusCode);
    }
    if (!cookieJarPath.empty()) {
        std::lock_guard<std::mutex> fileLk(detail::cookieFileMutex());
        curl_easy_cleanup(curl);
    } else {
        curl_easy_cleanup(curl);
    }
    return res;
}
#endif

} // namespace gclient::http
