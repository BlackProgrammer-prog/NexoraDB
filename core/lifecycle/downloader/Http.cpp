#include "Lifecycle.h"
#include <algorithm>
#include <cstdio>
#include <curl/curl.h>
#include <mutex>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace nexora::lifecycle {
namespace {
struct Curl {
    CURL *ptr = curl_easy_init();
    ~Curl() { curl_easy_cleanup(ptr); }
};
struct Url {
    CURLU *ptr = curl_url();
    ~Url() { curl_url_cleanup(ptr); }
};
void validate_url(const std::string &url) {
    Url parsed;
    if (url.size() > 4096 || curl_url_set(parsed.ptr, CURLUPART_URL, url.c_str(), 0) != CURLUE_OK)
        throw Error(ErrorCode::Invalid, "Invalid HTTPS URL");
    auto part = [&](CURLUPart p) {
        char *v = nullptr;
        if (curl_url_get(parsed.ptr, p, &v, 0) != CURLUE_OK)
            return std::string();
        std::string out(v);
        curl_free(v);
        return out;
    };
    static const std::vector<std::string> hosts = {"api.github.com",
                                                   "github.com",
                                                   "objects.githubusercontent.com",
                                                   "release-assets.githubusercontent.com",
                                                   "files.pythonhosted.org",
                                                   "pypi.org"};
    auto host = part(CURLUPART_HOST), port = part(CURLUPART_PORT);
    if (part(CURLUPART_SCHEME) != "https" || !part(CURLUPART_USER).empty() ||
        !part(CURLUPART_PASSWORD).empty() || (!port.empty() && port != "443") ||
        std::find(hosts.begin(), hosts.end(), host) == hosts.end())
        throw Error(ErrorCode::Permission,
                    "HTTPS URL host is outside the public release registry allowlist");
}
struct Transfer {
    std::string body;
    FILE *file = nullptr;
    uint64_t count = 0, limit = 0;
    std::atomic_bool *cancel = nullptr;
    std::function<void(uint64_t, uint64_t)> progress;
    bool too_large = false, callback_failed = false;
};
size_t receive(char *data, size_t size, size_t count, void *ctx) {
    auto &t = *static_cast<Transfer *>(ctx);
    size_t bytes = size * count;
    if (bytes > t.limit - t.count) {
        t.too_large = true;
        return 0;
    }
    t.count += bytes;
    if (t.file)
        return fwrite(data, 1, bytes, t.file);
    try {
        t.body.append(data, bytes);
        return bytes;
    } catch (...) {
        t.callback_failed = true;
        return 0;
    }
}
int progress(void *ctx, curl_off_t total, curl_off_t current, curl_off_t, curl_off_t) {
    auto &t = *static_cast<Transfer *>(ctx);
    if (t.cancel && t.cancel->load())
        return 1;
    try {
        if (t.progress)
            t.progress(static_cast<uint64_t>(std::max<curl_off_t>(0, current)),
                       static_cast<uint64_t>(std::max<curl_off_t>(0, total)));
    } catch (...) {
        t.callback_failed = true;
        return 1;
    }
    return 0;
}
class Http final : public IHttpClient {
    int timeout_, retries_;
    HttpResponse transfer(std::string url, Transfer &t) {
        for (int redirect = 0; redirect <= 5; ++redirect) {
            validate_url(url);
            Curl handle;
            if (!handle.ptr)
                throw Error(ErrorCode::Network, "Cannot initialize HTTP client");
            curl_easy_setopt(handle.ptr, CURLOPT_URL, url.c_str());
            curl_easy_setopt(handle.ptr, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
            curl_easy_setopt(handle.ptr, CURLOPT_FOLLOWLOCATION, 0L);
            curl_easy_setopt(handle.ptr, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(handle.ptr, CURLOPT_SSL_VERIFYHOST, 2L);
            curl_easy_setopt(handle.ptr, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
            if (t.cancel && t.cancel->load())
                throw Error(ErrorCode::Cancelled, "Download cancelled before sending request");
            curl_easy_setopt(handle.ptr, CURLOPT_CONNECTTIMEOUT, 10L);
            curl_easy_setopt(handle.ptr, CURLOPT_TIMEOUT, static_cast<long>(timeout_));
            curl_easy_setopt(handle.ptr, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(handle.ptr, CURLOPT_LOW_SPEED_TIME, 15L);
            curl_easy_setopt(handle.ptr, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(handle.ptr, CURLOPT_PROXY, "");
            curl_easy_setopt(handle.ptr, CURLOPT_USERAGENT, "NexoraDB-lifecycle/1");
            curl_easy_setopt(handle.ptr, CURLOPT_WRITEFUNCTION, receive);
            curl_easy_setopt(handle.ptr, CURLOPT_WRITEDATA, &t);
            curl_easy_setopt(handle.ptr, CURLOPT_XFERINFOFUNCTION, progress);
            curl_easy_setopt(handle.ptr, CURLOPT_XFERINFODATA, &t);
            curl_easy_setopt(handle.ptr, CURLOPT_NOPROGRESS, 0L);
            auto rc = curl_easy_perform(handle.ptr);
            long status = 0;
            curl_easy_getinfo(handle.ptr, CURLINFO_RESPONSE_CODE, &status);
            if (t.cancel && t.cancel->load())
                throw Error(ErrorCode::Cancelled, "Download cancelled");
            if (t.too_large)
                throw Error(ErrorCode::Invalid, "HTTP response exceeds configured size limit");
            if (t.callback_failed)
                throw Error(ErrorCode::Io, "Download callback failed");
            if (rc != CURLE_OK)
                throw Error(ErrorCode::Network,
                            std::string("HTTPS transfer failed: ") + curl_easy_strerror(rc));
            if (status >= 300 && status < 400) {
                char *next = nullptr;
                curl_easy_getinfo(handle.ptr, CURLINFO_REDIRECT_URL, &next);
                if (!next)
                    throw Error(ErrorCode::Network, "Redirect without destination");
                url = next;
                // Never append redirect response bytes to the artifact.
                t.body.clear();
                t.count = 0;
                if (t.file) {
                    rewind(t.file);
#ifndef _WIN32
                    if (ftruncate(fileno(t.file), 0) != 0)
                        throw Error(ErrorCode::Io, "Cannot reset download");
#endif
                }
                continue;
            }
            if (status == 429 || status == 403)
                throw Error(ErrorCode::RateLimited,
                            "Release registry rate limited or denied request");
            if (status < 200 || status >= 300)
                throw Error(ErrorCode::Network, "Release registry HTTP " + std::to_string(status));
            return {status, std::move(t.body)};
        }
        throw Error(ErrorCode::Network, "Too many HTTPS redirects");
    }

  public:
    Http(int timeout, int retries) : timeout_(timeout), retries_(retries) {
        if (timeout <= 0 || timeout > 600 || retries < 0 || retries > 3)
            throw Error(ErrorCode::Invalid, "Invalid download timeouts/retries");
        static std::once_flag once;
        std::call_once(once, [] {
            if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0)
                throw Error(ErrorCode::Network, "curl global init failed");
        });
    }
    HttpResponse get(const std::string &url, size_t max, std::atomic_bool *cancel) override {
        for (int attempt = 0;; ++attempt) {
            Transfer t;
            t.limit = max;
            t.cancel = cancel;
            try {
                return transfer(url, t);
            } catch (const Error &e) {
                if (e.code != ErrorCode::Network || attempt >= retries_)
                    throw;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100 * (attempt + 1)));
        }
    }
    void download(const Artifact &a, const fs::path &output, std::atomic_bool *cancel,
                  std::function<void(uint64_t, uint64_t)> callback) override {
#ifdef _WIN32
        (void)a;
        (void)output;
        (void)cancel;
        (void)callback;
        throw Error(ErrorCode::Unsupported, "Windows secure artifact staging is not implemented");
#else
        if (fs::space(output.parent_path()).available < a.size * 2)
            throw Error(ErrorCode::Io, "Insufficient staging disk space");
        for (int attempt = 0;; ++attempt) {
            int fd =
                open(output.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd < 0)
                throw Error(ErrorCode::Io, "Cannot create exclusive download file");
            FILE *file = fdopen(fd, "wb");
            if (!file) {
                close(fd);
                unlink(output.c_str());
                throw Error(ErrorCode::Io, "Cannot open download stream");
            }
            Transfer t;
            t.file = file;
            t.limit = a.size;
            t.cancel = cancel;
            t.progress = callback;
            try {
                transfer(a.url, t);
                if (t.count != a.size)
                    throw Error(ErrorCode::Invalid, "Artifact length mismatch");
                if (fflush(file) != 0 || fsync(fd) != 0)
                    throw Error(ErrorCode::Io, "Artifact durability failed");
                int rc = fclose(file);
                file = nullptr;
                if (rc != 0)
                    throw Error(ErrorCode::Io, "Artifact close failed");
                if (sha256(output) != a.digest)
                    throw Error(ErrorCode::Untrusted, "Artifact SHA256 mismatch");
                return;
            } catch (const Error &e) {
                if (file)
                    fclose(file);
                unlink(output.c_str());
                if (e.code != ErrorCode::Network || attempt >= retries_)
                    throw;
            } catch (...) {
                if (file)
                    fclose(file);
                unlink(output.c_str());
                throw;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100 * (attempt + 1)));
        }
#endif
    }
};
} // namespace
std::unique_ptr<IHttpClient> make_http_client(int timeout, int retries) {
    return std::make_unique<Http>(timeout, retries);
}
} // namespace nexora::lifecycle
