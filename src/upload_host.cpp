// Copyright 2026 Reality Software Entertainment. MIT licensed.

#include "upload_host.hpp"

#include <algorithm>

#include "storage.hpp"

namespace ravensight {
namespace detail {

const std::vector<std::string>& builtin_upload_hosts() {
    static const std::vector<std::string> hosts{"files.ravensight.io"};
    return hosts;
}

const std::vector<std::string>& builtin_legacy_upload_host_sha256() {
    // The storage hosts the API signs for today, kept until our own files
    // host is switched on; see the platform's files domain plan.
    static const std::vector<std::string> digests{
        "122a74a5f5c4b2117d5164b9ee95b65acdcf84a07cd7f61f9c7866e77dce5d3b",
        "06c38eaa529f42579c9f1c736ab9dedcb576ed537a927fc107ba49db7ba6e5b6",
        "d6659f726f4a58691c4004f477056bc8ea49bbc3a2e5215b7fea69cb0224a649",
    };
    return digests;
}

bool upload_url_allowed(const std::string& url,
                        const std::vector<std::string>& allowed_hosts,
                        const std::vector<std::string>& legacy_sha256) {
    static const std::size_t max_length = 8192;
    static const std::string scheme = "https://";
    if (url.empty() || url.size() > max_length) return false;
    for (const char ch : url) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x21 || c > 0x7E) return false;
        if (c == '@' || c == '\\' || c == '#') return false;
    }
    if (url.compare(0, scheme.size(), scheme) != 0) return false;
    const std::size_t slash = url.find('/', scheme.size());
    std::string host = url.substr(scheme.size(), slash == std::string::npos ? std::string::npos : slash - scheme.size());
    if (host.empty()) return false;
    for (char& ch : host) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '-';
        if (!ok) return false;
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    if (std::find(allowed_hosts.begin(), allowed_hosts.end(), host) != allowed_hosts.end()) return true;
    if (legacy_sha256.empty()) return false;
    const std::string digest = sha256_hex(host);
    return std::find(legacy_sha256.begin(), legacy_sha256.end(), digest) != legacy_sha256.end();
}

bool upload_url_allowed(const std::string& url) {
    return upload_url_allowed(url, builtin_upload_hosts(), builtin_legacy_upload_host_sha256());
}

} // namespace detail
} // namespace ravensight
