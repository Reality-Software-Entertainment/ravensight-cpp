// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// The game's end of the playtest pause hook: a non-blocking loopback socket
// polled from tick(). Every rule (handshake, line cap, requests, watchdog)
// lives in playtest_core.hpp; this file only moves bytes. The nonce from
// RAVENSIGHT_PLAYTEST_CONTROL is the handshake key: it is kept in memory,
// never sent, never logged and never written anywhere.

#include "ravensight/playtest_control.hpp"

#include <chrono>
#include <cstdlib>

#include "playtest_core.hpp"
#include "ravensight/version.hpp"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace ravensight {

namespace {

#if defined(_WIN32)
using Socket = SOCKET;
const Socket kNoSocket = INVALID_SOCKET;
void close_socket(Socket s) { closesocket(s); }
bool would_block() { return WSAGetLastError() == WSAEWOULDBLOCK; }
bool in_progress() {
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
}
bool set_nonblocking(Socket s) {
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
}
#else
using Socket = int;
const Socket kNoSocket = -1;
void close_socket(Socket s) { ::close(s); }
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
bool in_progress() { return errno == EINPROGRESS || errno == EINTR; }
bool set_nonblocking(Socket s) {
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
#endif

#if defined(MSG_NOSIGNAL)
const int kSendFlags = MSG_NOSIGNAL;
#else
const int kSendFlags = 0;
#endif

using SteadyClock = std::chrono::steady_clock;

std::string read_env(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

}  // namespace

struct PlaytestControl::Impl {
    bool active = false;
    int port = 0;
    std::string nonce;
    std::string engine;
    std::function<bool(double)> handler;
    bool unscaled_time_stops = false;
    std::shared_ptr<playtest::TimeCore> core;
    std::unique_ptr<playtest::Channel> channel;
    Socket sock = kNoSocket;
    bool connecting = false;
    bool connected = false;
    bool ended = false;
    int attempts = 0;
    SteadyClock::time_point next_attempt{};
    std::string outgoing;

    void drop_socket() {
        if (sock != kNoSocket) close_socket(sock);
        sock = kNoSocket;
        connecting = false;
        connected = false;
    }

    // Ends the channel for good: the game gets its own clock back.
    void end() {
        if (ended) return;
        ended = true;
        drop_socket();
        outgoing.clear();
        if (channel) channel->Close();
        nonce.assign(nonce.size(), '0');
    }

    void start_attempt() {
        ++attempts;
        next_attempt = SteadyClock::now() + std::chrono::milliseconds(playtest::ConnectIntervalMs);
        sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == kNoSocket) return;
        if (!set_nonblocking(sock)) { drop_socket(); return; }
#if defined(SO_NOSIGPIPE)
        int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<unsigned short>(port));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) {
            on_connected();
        } else if (in_progress()) {
            connecting = true;
        } else {
            drop_socket();
        }
    }

    // A pending connect: done, failed or still going (no wait).
    void poll_connect() {
        fd_set writable, failed;
        FD_ZERO(&writable);
        FD_ZERO(&failed);
        FD_SET(sock, &writable);
        FD_SET(sock, &failed);
        timeval zero{0, 0};
        const int ready = ::select(static_cast<int>(sock) + 1, nullptr, &writable, &failed, &zero);
        if (ready == 0) {
            if (SteadyClock::now() >= next_attempt) drop_socket();  // give this attempt up
            return;
        }
        int error = 0;
        socklen_t length = sizeof error;
        if (ready < 0 || getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0 || error != 0) {
            drop_socket();
            return;
        }
        on_connected();
    }

    void on_connected() {
        connecting = false;
        connected = true;
        int one = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        // Plain C++ has no engine clock: "callback" with a handler, else "none".
        // The 3D view and frames are offered only with a provider registered now, and never by a "none" hello.
        const playtest::HelloMode mode = playtest::HelloModeFor(false, static_cast<bool>(handler), unscaled_time_stops,
                                                                static_cast<bool>(core->ViewProvider), core->OffersFrame());
        channel->SayHello("cpp", RAVENSIGHT_VERSION, engine, mode.PauseMode, mode.Unscaled, mode.Capable, mode.OfferView3d,
                          mode.OfferFrame);
    }

    // Reads everything waiting; false when the runner went away.
    bool read_all() {
        char buffer[8192];
        for (;;) {
            const auto got = ::recv(sock, buffer, sizeof buffer, 0);
            if (got > 0) {
                channel->Receive(std::string(buffer, static_cast<std::size_t>(got)));
                if (channel->Closed) return false;
                continue;
            }
            if (got == 0) return false;
            return would_block();
        }
    }

    bool write_all() {
        while (!outgoing.empty()) {
            const auto sent = ::send(sock, outgoing.data(), static_cast<int>(outgoing.size()), kSendFlags);
            if (sent > 0) { outgoing.erase(0, static_cast<std::size_t>(sent)); continue; }
            return sent < 0 && would_block();
        }
        return true;
    }

    void tick(double real_ms, double scaled_ms) {
        if (!active || ended) return;
        if (!connected) {
            if (connecting) poll_connect();
            if (!connected && !connecting) {
                if (attempts >= playtest::ConnectAttempts) { end(); return; }
                if (attempts == 0 || SteadyClock::now() >= next_attempt) start_attempt();
            }
        }
        if (connected && !read_all()) { end(); return; }
        channel->Tick(real_ms, scaled_ms);
        if (channel->Closed) { end(); return; }
        if (connected && !write_all()) end();
    }
};

PlaytestControl::PlaytestControl(const PlaytestControlOptions& options) : impl_(new Impl) {
    Impl& s = *impl_;
    s.engine = options.engine;
    Impl* self = impl_.get();
    // The core asks this before every change of the scale the game runs at.
    s.core = std::make_shared<playtest::TimeCore>(1.0, [self](double scale) {
        if (!self->handler) return true;
        try {
            return self->handler(scale);
        } catch (...) {
            return false;
        }
    });
    if (!should_activate(read_env, platform(), !options.playtest_control)) return;
    if (!playtest::ParseControl(read_env("RAVENSIGHT_PLAYTEST_CONTROL"), s.port, s.nonce)) return;
    const std::string challenge = playtest::NewChallenge();
    if (challenge.empty()) {  // no cryptographic random source: stay off
        s.nonce.assign(s.nonce.size(), '0');
        return;
    }
#if defined(_WIN32)
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
#endif
    s.active = true;
    s.channel.reset(new playtest::Channel(s.nonce, read_env("RAVENSIGHT_PLAYTEST_RUN_ID"),
                                          challenge, s.core,
                                          [self](const std::string& line) { self->outgoing += line; }));
}

PlaytestControl::~PlaytestControl() {
    close();
#if defined(_WIN32)
    if (impl_->active) WSACleanup();
#endif
}

void PlaytestControl::set_time_handler(std::function<bool(double)> handler, bool unscaled_time_stops) {
    impl_->handler = std::move(handler);
    impl_->unscaled_time_stops = unscaled_time_stops;
}

void PlaytestControl::set_view_provider(std::function<std::optional<View3d>()> provider) {
    impl_->core->ViewProvider = std::move(provider);
}

void PlaytestControl::set_frame_provider(std::function<std::optional<Frame>()> provider) {
    impl_->core->DeferredFrameProvider = nullptr;
    impl_->core->FrameProvider = std::move(provider);
}

void PlaytestControl::set_deferred_frame_provider(std::function<void(FrameCallback)> provider) {
    impl_->core->FrameProvider = nullptr;
    impl_->core->DeferredFrameProvider = std::move(provider);
}

void PlaytestControl::tick(double real_ms, double scaled_ms) { impl_->tick(real_ms, scaled_ms); }

double PlaytestControl::time_scale() const { return impl_->core->EngineScale(); }

bool PlaytestControl::active() const { return impl_->active; }

bool PlaytestControl::authenticated() const {
    return impl_->channel && impl_->channel->Authenticated && !impl_->ended;
}

bool PlaytestControl::closed() const { return !impl_->active || impl_->ended; }

void PlaytestControl::close() {
    if (impl_->active) impl_->end();
}

bool PlaytestControl::should_activate(const std::function<std::string(const char*)>& env,
                                      const std::string& platform_name, bool switched_off) {
    return playtest::ShouldActivate(env, platform_name, switched_off);
}

const char* PlaytestControl::platform() {
#if defined(_WIN32) || defined(__linux__) && !defined(__ANDROID__)
    return "desktop";
#elif defined(__APPLE__) && TARGET_OS_OSX
    return "desktop";
#else
    return "other";
#endif
}

}  // namespace ravensight
