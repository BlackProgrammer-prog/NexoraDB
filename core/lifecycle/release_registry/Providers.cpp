#include "Lifecycle.h"
#include <algorithm>
#include <regex>

namespace nexora::lifecycle {
namespace {
Version tag_version(std::string s) {
    if (s.starts_with("v"))
        s.erase(0, 1);
    return Version::parse(s);
}
class Github final : public IReleaseProvider {
    IHttpClient &http_;
    std::string repository_;

  public:
    Github(IHttpClient &h, std::string r) : http_(h), repository_(std::move(r)) {
        if (!std::regex_match(repository_, std::regex("[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+")))
            throw Error(ErrorCode::Invalid, "Invalid GitHub repository");
    }
    std::string name() const override { return "github:" + repository_; }
    std::vector<Release> discover(bool prerelease) override {
        std::vector<Release> releases;
        // Bound pagination; discovering older releases is not an upgrade-path proof.
        for (int page = 1; page <= 5; ++page) {
            auto response = http_.get("https://api.github.com/repos/" + repository_ +
                                          "/releases?per_page=100&page=" + std::to_string(page),
                                      4 * 1024 * 1024);
            auto data = Json::parse(response.body);
            if (!data.is_array())
                throw Error(ErrorCode::Invalid, "Invalid GitHub release response");
            for (auto &item : data) {
                if (item.value("draft", false) || (!prerelease && item.value("prerelease", false)))
                    continue;
                std::optional<Version> v;
                try {
                    v = tag_version(item.at("tag_name"));
                } catch (const Error &) {
                    continue;
                }
                if (!prerelease && !v->prerelease.empty())
                    continue;
                std::string notes = item.contains("body") && item.at("body").is_string()
                                        ? item.at("body").get<std::string>()
                                        : "";
                Release release{*v, name(), std::move(notes), {}};
                for (auto &a : item.at("assets")) {
                    std::string digest = a.value("digest", Json()).is_string()
                                             ? a.at("digest").get<std::string>()
                                             : "";
                    if (digest.starts_with("sha256:"))
                        digest.erase(0, 7);
                    release.artifacts.push_back({a.at("name"), a.at("browser_download_url"), digest,
                                                 "", "", "unknown", a.at("name"), a.at("size")});
                }
                releases.push_back(std::move(release));
            }
            if (data.size() < 100)
                break;
        }
        return releases;
    }
};
class Pypi final : public IReleaseProvider {
    IHttpClient &http_;
    std::string project_;

  public:
    Pypi(IHttpClient &h, std::string p) : http_(h), project_(std::move(p)) {
        if (!std::regex_match(project_, std::regex("[A-Za-z0-9][A-Za-z0-9_.-]{0,127}")))
            throw Error(ErrorCode::Invalid, "Invalid PyPI project");
    }
    std::string name() const override { return "pypi:" + project_; }
    std::vector<Release> discover(bool prerelease) override {
        auto response = http_.get("https://pypi.org/pypi/" + project_ + "/json", 8 * 1024 * 1024);
        auto data = Json::parse(response.body);
        std::vector<Release> releases;
        if (!data.at("releases").is_object())
            throw Error(ErrorCode::Invalid, "Invalid PyPI response");
        for (auto &[tag, files] : data.at("releases").items()) {
            std::optional<Version> v;
            try {
                v = Version::parse(tag);
            } catch (const Error &) {
                continue;
            }
            if (!prerelease && !v->prerelease.empty())
                continue;
            Release release{*v, name(), "PyPI release; see project changelog", {}};
            for (auto &a : files) {
                if (a.value("yanked", false))
                    continue;
                release.artifacts.push_back({a.at("filename"), a.at("url"),
                                             a.at("digests").at("sha256"), "", "", "pip",
                                             a.at("filename"), a.at("size")});
            }
            if (!release.artifacts.empty())
                releases.push_back(std::move(release));
        }
        return releases;
    }
};
} // namespace
std::unique_ptr<IReleaseProvider> github_provider(IHttpClient &h, std::string r) {
    return std::make_unique<Github>(h, std::move(r));
}
std::unique_ptr<IReleaseProvider> pypi_provider(IHttpClient &h, std::string p) {
    return std::make_unique<Pypi>(h, std::move(p));
}
Json discover_cached(IReleaseProvider &p, const fs::path &cache, bool offline, bool prerelease) {
    auto cached = [&](std::string warning) {
        if (!fs::exists(cache))
            throw Error(ErrorCode::Offline, "No cached release metadata: " + warning);
        auto result = read_json(cache);
        if (result.at("source") != p.name() || result.at("include_prerelease") != prerelease)
            throw Error(ErrorCode::Invalid, "Release cache belongs to a different source/filter");
        result["cached"] = true;
        result["warning"] = warning;
        return result;
    };
    if (offline)
        return cached("Offline operation; discovery cache does not authorize installation");
    try {
        auto releases = p.discover(prerelease);
        Json rows = Json::array();
        std::sort(releases.begin(), releases.end(),
                  [](auto &a, auto &b) { return a.version > b.version; });
        for (auto &r : releases) {
            Json artifacts = Json::array();
            for (auto &a : r.artifacts)
                artifacts.push_back({{"id", a.id},
                                     {"url", a.url},
                                     {"sha256", a.digest},
                                     {"size", a.size},
                                     {"provider", a.provider}});
            rows.push_back({{"version", r.version.str()},
                            {"notes", r.notes},
                            {"artifacts", artifacts},
                            {"trusted_for_installation", false}});
        }
        Json result = {{"source", p.name()},
                       {"checked_at", now_seconds()},
                       {"include_prerelease", prerelease},
                       {"cached", false},
                       {"releases", rows}};
        atomic_write(cache, result.dump());
        return result;
    } catch (const Error &e) {
        return cached(e.what());
    } catch (const Json::exception &e) {
        return cached(std::string("Invalid registry JSON: ") + e.what());
    }
}
} // namespace nexora::lifecycle
