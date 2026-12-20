#include "Installation.h"
#include "Lifecycle.h"
#include <algorithm>
#include <regex>
#include <set>
#include <sodium.h>

namespace nexora::lifecycle {
namespace {
void require(bool condition, const std::string &message) {
    if (!condition)
        throw Error(ErrorCode::Invalid, message);
}
bool strings(const Json &j) {
    return j.is_array() && std::all_of(j.begin(), j.end(), [](const Json &s) {
               return s.is_string() && !s.get<std::string>().empty();
           });
}
void hex_decode(const std::string &hex, unsigned char *out, size_t size) {
    if (hex.size() != size * 2 ||
        sodium_hex2bin(out, size, hex.data(), hex.size(), nullptr, nullptr, nullptr) != 0)
        throw Error(ErrorCode::Untrusted, "Invalid signing key or signature encoding");
}
} // namespace
Manifest Manifest::parse(const Json &d) {
    try {
        require(d.is_object() && d.at("schema_version") == 1, "Unsupported manifest schema");
        Manifest m;
        m.data = d;
        m.version = Version::parse(d.at("version"));
        require(d.at("sequence").is_number_unsigned() && d.at("sequence").get<uint64_t>() > 0,
                "Invalid manifest sequence");
        m.sequence = d.at("sequence");
        m.expires = d.at("expires_at").get<int64_t>();
        require(d.at("issued_at").is_number_integer() && d.at("issued_at").get<int64_t>() > 0 &&
                    m.expires > d.at("issued_at").get<int64_t>(),
                "Invalid manifest dates");
        for (const auto *key : {"channel", "release_date", "release_type", "security_severity",
                                "changelog", "status"})
            require(d.at(key).is_string(), std::string("Missing manifest string: ") + key);
        require(d.at("channel") == "stable" || d.at("channel") == "prerelease", "Invalid channel");
        require(d.at("release_type") == "patch" || d.at("release_type") == "minor" ||
                    d.at("release_type") == "major" || d.at("release_type") == "security" ||
                    d.at("release_type") == "maintenance",
                "Invalid release type");
        const std::set<std::string> severities = {"none", "low", "moderate", "high", "critical"};
        require(severities.contains(d.at("security_severity").get<std::string>()),
                "Invalid security severity");
        require(d.at("channel") != "stable" || m.version.prerelease.empty(),
                "Stable release has prerelease version");
        for (const auto *key : {"operating_systems", "architectures", "python_versions",
                                "upgrade_from", "intermediate_versions", "advisories"})
            require(strings(d.at(key)), std::string("Invalid manifest array: ") + key);
        require(!d.at("upgrade_from").empty(), "Explicit upgrade transitions required");
        for (auto &v : d.at("upgrade_from"))
            Version::parse(v);
        for (auto &v : d.at("intermediate_versions"))
            Version::parse(v);
        for (const auto *key : {"restart_required", "backup_required", "rollback_eligible"})
            require(d.at(key).is_boolean(), std::string("Invalid manifest boolean: ") + key);
        require(d.at("migrations").is_array(), "Migration plan must be an array");
        for (auto &migration : d.at("migrations")) {
            require(migration.is_object() && migration.at("id").is_string() &&
                        migration.at("reversible").is_boolean(),
                    "Invalid migration plan");
        }
        const auto &component_formats =
            d.contains("component_formats") ? d.at("component_formats") : d.at("formats");
        require(component_formats.is_object() && !component_formats.empty(),
                "Missing format compatibility");
        if (!d.contains("component_formats"))
            for (const auto *key : {"storage", "wal", "catalog", "index", "protocol"})
                require(component_formats.contains(key), "Incomplete legacy format contract");
        for (const auto &[key, f] : component_formats.items()) {
            require(f.at("read").is_array() && !f.at("read").empty() &&
                        f.at("write").is_number_unsigned(),
                    "Invalid format compatibility");
            for (auto &n : f.at("read"))
                require(n.is_number_unsigned(), "Invalid format version");
        }
        require(d.at("rollout_percent").is_number_unsigned() &&
                    d.at("rollout_percent").get<unsigned>() <= 100,
                "Invalid rollout percentage");
        require(d.at("minimum_free_bytes").is_number_unsigned(), "Invalid disk budget");
        require(d.at("artifacts").is_array() && !d.at("artifacts").empty() &&
                    d.at("artifacts").size() <= 128,
                "Missing/too many artifacts");
        std::set<std::string> ids;
        for (const auto &a : d.at("artifacts")) {
            Artifact artifact{
                a.at("id"),   a.at("url"),      a.at("sha256"),   a.at("os"),
                a.at("arch"), a.at("provider"), a.at("filename"), a.at("size").get<uint64_t>()};
            require(std::regex_match(artifact.id, std::regex("[A-Za-z0-9_.-]{1,128}")) &&
                        ids.insert(artifact.id).second,
                    "Invalid/duplicate artifact id");
            require(std::regex_match(artifact.digest, std::regex("[0-9a-f]{64}")),
                    "Invalid SHA256 digest");
            require(a.at("size").is_number_unsigned() && artifact.size > 0 &&
                        artifact.size <= 4ULL * 1024 * 1024 * 1024,
                    "Invalid artifact size");
            require(artifact.filename == fs::path(artifact.filename).filename() &&
                        artifact.filename != "." && artifact.filename != ".." &&
                        !artifact.filename.empty(),
                    "Invalid artifact filename");
            require(artifact.url.starts_with("https://"), "Artifact requires HTTPS");
            require(!artifact.os.empty() && !artifact.arch.empty() && !artifact.provider.empty(),
                    "Incomplete artifact platform");
            m.artifacts.push_back(std::move(artifact));
        }
        for (const auto &a : m.artifacts)
            release_wheels(m, a);
        return m;
    } catch (const Json::exception &e) {
        throw Error(ErrorCode::Invalid, std::string("Invalid manifest: ") + e.what());
    }
}
Manifest verify_manifest(const Json &envelope, const Trust &trust, int64_t now) {
    if (sodium_init() < 0)
        throw Error(ErrorCode::Untrusted, "Crypto initialization failed");
    if (trust.expires <= now)
        throw Error(ErrorCode::Expired, "Trust root expired; offline reprovisioning required");
    try {
        if (envelope.at("key_id") != trust.key_id || trust.key_id.empty())
            throw Error(ErrorCode::Untrusted, "Unknown/revoked signing key");
        std::string payload = envelope.at("signed"), signature = envelope.at("signature");
        if (payload.size() > 1024 * 1024)
            throw Error(ErrorCode::Invalid, "Manifest too large");
        unsigned char key[crypto_sign_PUBLICKEYBYTES], sig[crypto_sign_BYTES];
        hex_decode(trust.public_key_hex, key, sizeof(key));
        hex_decode(signature, sig, sizeof(sig));
        if (crypto_sign_verify_detached(sig,
                                        reinterpret_cast<const unsigned char *>(payload.data()),
                                        payload.size(), key) != 0)
            throw Error(ErrorCode::Untrusted, "Release signature verification failed");
        auto m = Manifest::parse(Json::parse(payload));
        if (m.expires <= now)
            throw Error(ErrorCode::Expired, "Release metadata expired");
        if (m.data.at("issued_at").get<int64_t>() > now + 300)
            throw Error(ErrorCode::Untrusted, "Release metadata issued in the future");
        if (m.sequence < trust.minimum_sequence)
            throw Error(ErrorCode::Rollback, "Release below trusted sequence floor");
        if (m.data.at("status") != "published")
            throw Error(ErrorCode::Untrusted, "Release is withdrawn or not published");
        return m;
    } catch (const Json::exception &e) {
        throw Error(ErrorCode::Invalid, std::string("Invalid signed envelope: ") + e.what());
    }
}
} // namespace nexora::lifecycle
