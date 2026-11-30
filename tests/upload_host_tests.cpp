// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// The upload host check, version 1: every shared case, the length limit and
// the built-in lists. Pure, no network. The report flow tests that use it
// (a refused address sends nothing, a redirect is not followed) are in
// client_tests.cpp, and the real transport's redirect refusal is checked
// against a local socket at the end of this file.

#include <string>
#include <vector>

#include "ravensight/json.hpp"
#include "storage.hpp"
#include "test_runner.hpp"
#include "upload_host.hpp"

#if !defined(_WIN32)
#include <atomic>
#include <thread>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include "ravensight/curl_transport.hpp"
#endif

using namespace ravensight;

namespace {

json::Value load_vectors() {
    // tests/fixtures/upload-host-vectors.json is a byte-identical copy of the
    // platform repo's docs/files-domain/upload-host-vectors.json.
    std::string text;
    detail::read_text_file(std::string(RAVENSIGHT_TEST_FIXTURES) + "/upload-host-vectors.json", text);
    return json::Value::parse(text);
}

std::vector<std::string> string_list(const json::Value& vectors, const char* key) {
    std::vector<std::string> out;
    const json::Value* list = vectors.find(key);
    if (list == nullptr) return out;
    for (std::size_t i = 0; i < list->size(); ++i) out.push_back(list->at(i).as_string());
    return out;
}

} // namespace

RS_TEST(upload_host_matches_every_shared_vector) {
    const json::Value vectors = load_vectors();
    double version = 0;
    vectors.get_number("version", version);
    CHECK_EQ(version, 1.0);
    const json::Value* cases = vectors.find("cases");
    REQUIRE(cases != nullptr && cases->size() >= 40);
    const std::vector<std::string> allowed = string_list(vectors, "allowedHosts");
    const std::vector<std::string> legacy{vectors.get_string("testLegacyHostSha256", "")};
    for (std::size_t i = 0; i < cases->size(); ++i) {
        const json::Value& c = cases->at(i);
        const json::Value* ok = c.find("ok");
        REQUIRE(ok != nullptr && ok->is_bool());
        const bool got = detail::upload_url_allowed(c.get_string("url", ""), allowed, legacy);
        if (!CHECK_EQ(got, ok->as_bool())) {
            std::printf("    case: %s\n", c.get_string("name", "").c_str());
        }
    }
}

RS_TEST(upload_host_refuses_one_past_the_length_limit) {
    const json::Value vectors = load_vectors();
    double max_length = 0;
    REQUIRE(vectors.get_number("maxLength", max_length));
    const std::size_t limit = static_cast<std::size_t>(max_length);
    CHECK_EQ(limit, std::size_t(8192));
    const std::string prefix = "https://files.ravensight.io/";
    const std::string exact = prefix + std::string(limit - prefix.size(), 'a');
    const std::string over = exact + "a";
    CHECK_EQ(exact.size(), limit);
    CHECK(detail::upload_url_allowed(exact));
    CHECK(!detail::upload_url_allowed(over));
}

RS_TEST(upload_host_built_in_lists_equal_the_shared_file) {
    const json::Value vectors = load_vectors();
    CHECK(detail::builtin_upload_hosts() == string_list(vectors, "allowedHosts"));
    CHECK(detail::builtin_legacy_upload_host_sha256() == string_list(vectors, "legacyHostSha256"));
    // The built-in lists are the defaults: the test legacy host is refused
    // and our own host is accepted without passing any list.
    CHECK(detail::upload_url_allowed("https://files.ravensight.io/reports/"));
    CHECK(!detail::upload_url_allowed("https://" + vectors.get_string("testLegacyHost", "x") + "/"));
}

RS_TEST(upload_host_digest_is_lower_hex_sha256_of_the_lower_case_host) {
    const json::Value vectors = load_vectors();
    CHECK_EQ(detail::sha256_hex(vectors.get_string("testLegacyHost", "")),
             vectors.get_string("testLegacyHostSha256", ""));
}

#if !defined(_WIN32)
// The real transport must not follow a redirect: a local server answers 302
// pointing at a second path and counts connections. The transport returns the
// 302 itself and makes exactly one request.
RS_TEST(curl_transport_does_not_follow_a_redirect) {
    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(server >= 0);
    int yes = 1;
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    REQUIRE(::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t length = sizeof(address);
    REQUIRE(::getsockname(server, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    REQUIRE(::listen(server, 4) == 0);
    const int port = ntohs(address.sin_port);
    std::atomic<int> connections{0};
    std::atomic<bool> stop{false};
    std::thread serve([&] {
        while (!stop.load()) {
            fd_set read_set;
            FD_ZERO(&read_set);
            FD_SET(server, &read_set);
            timeval wait{0, 100000};
            if (::select(server + 1, &read_set, nullptr, nullptr, &wait) <= 0) continue;
            const int peer = ::accept(server, nullptr, nullptr);
            if (peer < 0) continue;
            ++connections;
            std::string seen;
            char buffer[4096];
            while (seen.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::recv(peer, buffer, sizeof(buffer), 0);
                if (n <= 0) break;
                seen.append(buffer, static_cast<std::size_t>(n));
            }
            const std::string answer =
                "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:" + std::to_string(port) +
                "/elsewhere\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            ::send(peer, answer.data(), answer.size(), 0);
            ::close(peer);
        }
    });
    CurlTransport transport(5.0);
    Request request;
    request.method = "POST";
    request.url = "http://127.0.0.1:" + std::to_string(port) + "/upload";
    request.body = "x";
    const Response response = transport.send(request);
    stop = true;
    serve.join();
    ::close(server);
    CHECK_EQ(response.status, 302L);
    CHECK_EQ(connections.load(), 1);
}
#endif
