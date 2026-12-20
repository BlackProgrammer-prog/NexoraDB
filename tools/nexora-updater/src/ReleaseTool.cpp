#include "Installation.h"
#include <algorithm>
#include <iostream>
#include <map>
#include <sodium.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif
using namespace nexora::lifecycle;
namespace {
std::string to_hex(const unsigned char *bytes, size_t length) {
    std::string out(length * 2 + 1, '\0');
    sodium_bin2hex(out.data(), out.size(), bytes, length);
    out.pop_back();
    return out;
}
std::vector<unsigned char> decode(const std::string &text, size_t size) {
    std::vector<unsigned char> out(size);
    if (text.size() != size * 2 ||
        sodium_hex2bin(out.data(), size, text.data(), text.size(), nullptr, nullptr, nullptr) != 0)
        throw Error(ErrorCode::Invalid, "Invalid Ed25519 key encoding");
    return out;
}
uint64_t reserve_sequence(const fs::path &ledger) {
    FileLock exclusive(ledger.string() + ".lock");
    auto state = fs::exists(ledger) ? read_json(ledger) : Json{{"schema", 1}, {"sequence", 0}};
    if (state.at("schema") != 1)
        throw Error(ErrorCode::Invalid, "Unknown publisher sequence ledger");
    auto previous = state.at("sequence").get<uint64_t>();
    if (previous == UINT64_MAX)
        throw Error(ErrorCode::Invalid, "Publisher sequence exhausted");
    state["sequence"] = previous + 1;
    state["reserved_at"] = now_seconds();
    atomic_write(ledger, state.dump());
    return previous + 1;
}
} // namespace
int main(int argc, char **argv) {
    try {
        if (sodium_init() < 0)
            throw Error(ErrorCode::Untrusted, "Crypto initialization failed");
        if (argc < 2)
            throw Error(ErrorCode::Invalid,
                        "Usage: nexora-release keygen|manifest|validate|sign|verify --name value");
        std::map<std::string, std::string> args;
        for (int i = 2; i < argc; i += 2) {
            if (i + 1 >= argc || args.contains(argv[i]))
                throw Error(ErrorCode::Invalid, "Unique option/value pairs required");
            args[argv[i]] = argv[i + 1];
        }
        auto get = [&](const std::string &key) {
            if (!args.contains(key))
                throw Error(ErrorCode::Invalid, "Missing " + key);
            return args.at(key);
        };
        std::string command = argv[1];
        Json result;
        if (command == "keygen") {
            auto secret = fs::absolute(get("--secret")), pub = fs::absolute(get("--public"));
            if (fs::exists(secret) || fs::exists(pub))
                throw Error(ErrorCode::Conflict, "Refusing to overwrite a signing key");
            unsigned char pk[crypto_sign_PUBLICKEYBYTES], sk[crypto_sign_SECRETKEYBYTES];
            crypto_sign_keypair(pk, sk);
            atomic_write(secret, to_hex(sk, sizeof(sk)));
            sodium_memzero(sk, sizeof(sk));
            fs::permissions(secret, fs::perms::owner_read | fs::perms::owner_write);
            atomic_write(pub, Json{{"key_id", get("--key-id")},
                                   {"public_key_hex", to_hex(pk, sizeof(pk))},
                                   {"minimum_sequence", 1},
                                   {"expires_at", std::stoll(get("--expires-at"))}}
                                  .dump(2));
            result = {{"public", pub.string()}, {"secret_created", true}};
        } else if (command == "sequence") {
            result = {{"sequence", reserve_sequence(fs::absolute(get("--ledger")))}};
        } else if (command == "manifest") {
            auto payload = read_json(get("--template"));
            if (args.contains("--sequence-ledger"))
                payload["sequence"] = reserve_sequence(fs::absolute(get("--sequence-ledger")));
            auto directory = fs::canonical(get("--artifact-dir"));
            auto fill = [&](Json &a) {
                auto name = a.at("filename").get<std::string>();
                if (fs::path(name).filename() != name)
                    throw Error(ErrorCode::Invalid, "Artifact filename escapes artifact directory");
                auto file = directory / name;
                require_trusted_path(file, false);
                a["sha256"] = sha256(file);
                a["size"] = fs::file_size(file);
            };
            for (auto &a : payload.at("artifacts"))
                fill(a);
            if (payload.contains("python_environment"))
                for (auto &w : payload["python_environment"]["wheels"])
                    fill(w);
            auto m = Manifest::parse(Json::parse(payload.dump()));
            atomic_write(get("--output"), m.data.dump());
            result = {{"version", m.version.str()},
                      {"sequence", m.sequence},
                      {"payload_sha256", sha256_bytes(m.data.dump())}};
        } else if (command == "validate") {
            auto m = Manifest::parse(read_json(get("--manifest")));
            result = {{"valid", true}, {"version", m.version.str()}, {"sequence", m.sequence}};
        } else if (command == "sign") {
            auto payload = read_file(get("--manifest"), 1024 * 1024);
            auto m = Manifest::parse(Json::parse(payload));
            auto key_path = fs::absolute(get("--secret"));
            require_trusted_path(key_path, false);
#ifndef _WIN32
            struct stat mode{};
            if (stat(key_path.c_str(), &mode) != 0 || mode.st_uid != geteuid() ||
                (mode.st_mode & 0077) != 0)
                throw Error(ErrorCode::Permission,
                            "Private signing key must be owned by this user and private (0600)");
#endif
            auto key = decode(read_file(key_path, 256), crypto_sign_SECRETKEYBYTES);
            unsigned char sig[crypto_sign_BYTES];
            crypto_sign_detached(sig, nullptr,
                                 reinterpret_cast<const unsigned char *>(payload.data()),
                                 payload.size(), key.data());
            sodium_memzero(key.data(), key.size());
            atomic_write(get("--output"), Json{{"signed", payload},
                                               {"key_id", get("--key-id")},
                                               {"signature", to_hex(sig, sizeof(sig))}}
                                              .dump());
            result = {{"signed", true}, {"version", m.version.str()}, {"sequence", m.sequence}};
        } else if (command == "locks") {
            auto root = read_json(get("--trust"));
            Trust t{root.at("key_id"), root.at("public_key_hex"), root.at("minimum_sequence"),
                    root.at("expires_at")};
            auto m = verify_manifest(read_json(get("--envelope")), t, now_seconds());
            auto found = std::find_if(m.artifacts.begin(), m.artifacts.end(),
                                      [&](const auto &a) { return a.id == get("--artifact"); });
            if (found == m.artifacts.end())
                throw Error(ErrorCode::Invalid, "Authenticated artifact not found");
            auto wheels = release_wheels(m, *found);
            if (wheels.empty())
                throw Error(ErrorCode::Unsupported,
                            "Wheel locks require a managed Python artifact");
            fs::path directory = fs::absolute(get("--output-dir")),
                     wheelhouse = fs::canonical(get("--wheelhouse"));
            if (!fs::create_directory(directory))
                throw Error(ErrorCode::Conflict, "Lock output directory already exists");
            std::string application, dependencies;
            for (size_t i = 0; i < wheels.size(); ++i) {
                auto &w = wheels[i];
                auto file = wheelhouse / w.artifact.filename;
                require_trusted_path(file, false);
                if (fs::file_size(file) != w.artifact.size || sha256(file) != w.artifact.digest)
                    throw Error(ErrorCode::Untrusted, "Wheelhouse differs from signed release");
                (i == 0 ? application : dependencies) +=
                    w.name + "==" + w.version + " --hash=sha256:" + w.artifact.digest + "\n";
            }
            atomic_write(directory / "application.lock", application);
            atomic_write(directory / "dependencies.lock", dependencies);
            result = {{"version", m.version.str()},
                      {"wheels", wheels.size()},
                      {"output", directory.string()}};
        } else if (command == "verify") {
            auto trust = read_json(get("--trust"));
            Trust t{trust.at("key_id"), trust.at("public_key_hex"), trust.at("minimum_sequence"),
                    trust.at("expires_at")};
            auto m = verify_manifest(read_json(get("--envelope")), t, now_seconds());
            result = {{"verified", true}, {"version", m.version.str()}, {"sequence", m.sequence}};
        } else
            throw Error(ErrorCode::Invalid, "Unknown release command");
        std::cout << result.dump(2) << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << Json{{"error", e.what()}}.dump() << '\n';
        return 1;
    }
}
