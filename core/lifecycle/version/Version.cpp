#include "Lifecycle.h"
#include <charconv>
#include <limits>
#include <regex>
#include <sstream>

namespace nexora::lifecycle {
namespace {
std::vector<std::string> split(const std::string &s) {
    std::vector<std::string> parts;
    std::stringstream in(s);
    std::string p;
    while (std::getline(in, p, '.'))
        parts.push_back(p);
    return parts;
}
bool numeric(const std::string &s) {
    return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
}
uint64_t number(const std::string &s) {
    uint64_t value;
    auto result = std::from_chars(s.data(), s.data() + s.size(), value);
    if (result.ec != std::errc{} || result.ptr != s.data() + s.size())
        throw Error(ErrorCode::Invalid, "Invalid SemVer number");
    return value;
}
} // namespace
Version Version::parse(const std::string &input) {
    static const std::regex pattern(
        R"(^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?(?:\+([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?$)");
    std::smatch m;
    if (input.size() > 256 || !std::regex_match(input, m, pattern))
        throw Error(ErrorCode::Invalid, "Invalid SemVer: " + input.substr(0, 256));
    Version v{number(m[1]), number(m[2]), number(m[3]), m[4], m[5]};
    for (auto &id : split(v.prerelease))
        if (numeric(id) && id.size() > 1 && id[0] == '0')
            throw Error(ErrorCode::Invalid, "Leading zero in prerelease");
    return v;
}
std::string Version::str() const {
    return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch) +
           (prerelease.empty() ? "" : "-" + prerelease) + (build.empty() ? "" : "+" + build);
}
std::strong_ordering Version::operator<=>(const Version &other) const {
    if (auto c = major <=> other.major; c != 0)
        return c;
    if (auto c = minor <=> other.minor; c != 0)
        return c;
    if (auto c = patch <=> other.patch; c != 0)
        return c;
    if (prerelease.empty() && other.prerelease.empty())
        return std::strong_ordering::equal;
    if (prerelease.empty())
        return std::strong_ordering::greater;
    if (other.prerelease.empty())
        return std::strong_ordering::less;
    auto a = split(prerelease), b = split(other.prerelease);
    for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        if (a[i] == b[i])
            continue;
        bool na = numeric(a[i]), nb = numeric(b[i]);
        if (na && nb) {
            if (a[i].size() != b[i].size())
                return a[i].size() <=> b[i].size();
            return a[i] <=> b[i];
        }
        if (na != nb)
            return na ? std::strong_ordering::less : std::strong_ordering::greater;
        return a[i] <=> b[i];
    }
    return a.size() <=> b.size();
}
std::string release_type(const Version &a, const Version &b) {
    if (b <= a)
        return "none";
    if (a.major != b.major)
        return "major";
    if (a.minor != b.minor)
        return "minor";
    return "patch";
}
int64_t now_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace nexora::lifecycle
