// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// The upload host check, version 1. The API answers a screenshot report's
// upload request with a signed address; the SDK sends the image there only
// when the address passes this check. Pure: no network, testable alone.
// Not part of the public API; the unit tests include it directly.

#pragma once

#include <string>
#include <vector>

namespace ravensight {
namespace detail {

/// Ravensight's own files host.
const std::vector<std::string>& builtin_upload_hosts();

/// Lower case hex SHA-256 of each storage host the API signs for today, kept
/// until our own files host is switched on; see the platform's files domain
/// plan. Listed by digest only.
const std::vector<std::string>& builtin_legacy_upload_host_sha256();

/// True when url may receive an upload. The rules, in order:
///   1. 1 to 8192 characters.
///   2. every character printable ASCII, 0x21 to 0x7E.
///   3. none of  @  \  #  anywhere.
///   4. starts with exactly "https://" (lower case).
///   5. host = the text after "https://" up to the first "/" or the end.
///   6. host not empty, only A-Z a-z 0-9 . -
///   7. h = host in ASCII lower case.
///   8. h is exactly one of allowed_hosts, or the lower case hex SHA-256 of
///      h is one of legacy_sha256.
bool upload_url_allowed(const std::string& url,
                        const std::vector<std::string>& allowed_hosts,
                        const std::vector<std::string>& legacy_sha256);

/// The same check against the built-in lists.
bool upload_url_allowed(const std::string& url);

} // namespace detail
} // namespace ravensight
