// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// The playtest pause hook against tests/fixtures/pause-hook-vectors.json, a
// byte for byte copy of the platform's docs/playtest/pause-hook-vectors.json:
// control strings, activation, requests, sessions, limits, the handshake
// proofs and every answer the game must refuse. Then the real class over a
// loopback socket against a small fake runner (POSIX only).

#include <array>
#include <cmath>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "playtest_core.hpp"
#include "ravensight/playtest_control.hpp"
#include "storage.hpp"
#include "test_runner.hpp"

#if !defined(_WIN32)
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

using namespace ravensight;
using playtest::Json;

namespace {

Json vectors() {
    std::string text;
    detail::read_text_file(std::string(RAVENSIGHT_TEST_FIXTURES) + "/pause-hook-vectors.json", text);
    auto parsed = playtest::ParseJson(text);
    return parsed ? *parsed : Json();
}

bool same(const Json& a, const Json& b) {
    if (a.K == Json::Kind::Number && b.K == Json::Kind::Number) return std::fabs(a.N - b.N) < 0.001;
    return playtest::WriteJson(a) == playtest::WriteJson(b);
}

bool subset(const Json& actual, const Json& expected) {
    for (const auto& kv : expected.O) {
        const Json* v = actual.Get(kv.first);
        if (!v || !same(*v, kv.second)) return false;
    }
    return true;
}

const char* kPause = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"pause\"}";

}  // namespace

RS_TEST(pause_hook_vectors_load) {
    Json v = vectors();
    REQUIRE(v.IsObj());
    CHECK_EQ(v.Get("version")->N, 1.0);
    const Json* limits = v.Get("limits");
    REQUIRE(limits != nullptr);
    CHECK_EQ(limits->Get("protocol")->N, double(playtest::Protocol));
    CHECK_EQ(limits->Get("max_line_bytes")->N, double(playtest::MaxLineBytes));
    CHECK_EQ(limits->Get("connect_attempts")->N, double(playtest::ConnectAttempts));
    CHECK_EQ(limits->Get("connect_interval_ms")->N, double(playtest::ConnectIntervalMs));
    CHECK_EQ(limits->Get("timeout_ms_default")->N, double(playtest::TimeCore::TimeoutDefault));
    CHECK_EQ(limits->Get("timeout_ms_min")->N, double(playtest::TimeCore::TimeoutMin));
    CHECK_EQ(limits->Get("timeout_ms_max")->N, double(playtest::TimeCore::TimeoutMax));
    CHECK_EQ(limits->Get("advance_ms_min")->N, double(playtest::TimeCore::AdvanceMin));
    CHECK_EQ(limits->Get("advance_ms_max")->N, double(playtest::TimeCore::AdvanceMax));
    CHECK_EQ(limits->Get("advance_guard_extra_ms")->N, playtest::TimeCore::GuardExtra);
}

RS_TEST(pause_hook_control_strings) {
    Json v = vectors();
    REQUIRE(v.Get("control_strings") != nullptr);
    for (const Json& c : v.Get("control_strings")->A) {
        int port = 0;
        std::string nonce;
        const bool ok = playtest::ParseControl(c.Get("value")->S, port, nonce);
        CHECK_EQ(ok, c.Get("valid")->B);
        if (ok) {
            CHECK_EQ(port, int(c.Get("port")->N));
            CHECK_EQ(nonce, c.Get("nonce")->S);
        }
    }
}

RS_TEST(pause_hook_activation) {
    Json v = vectors();
    REQUIRE(v.Get("activation") != nullptr);
    for (const Json& c : v.Get("activation")->A) {
        const Json* env = c.Get("env");
        auto read = [env](const char* name) {
            const Json* e = env->Get(name);
            return e ? e->S : std::string();
        };
        const bool active = PlaytestControl::should_activate(read, c.Get("platform")->S, c.Get("switched_off")->B);
        if (!CHECK_EQ(active, c.Get("active")->B)) std::printf("    case: %s\n", c.Get("name")->S.c_str());
    }
    CHECK_EQ(std::string(PlaytestControl::platform()), std::string("desktop"));
}

RS_TEST(pause_hook_requests) {
    Json v = vectors();
    REQUIRE(v.Get("requests") != nullptr);
    for (const Json& c : v.Get("requests")->A) {
        playtest::TimeCore core;
        if (c.Get("start")->S == "paused") core.Handle(*playtest::ParseJson(kPause));
        auto answer = core.Handle(*c.Get("request"));
        const Json* expect = c.Get("expect");
        bool ok;
        if (expect->Has("error")) {
            ok = answer && answer->Has("error") && same(*answer->Get("error")->Get("code"), *expect->Get("error")) &&
                 subset(core.State(), *expect->Get("after"));
        } else {
            ok = answer && answer->Has("result") && subset(*answer->Get("result"), *expect->Get("result"));
        }
        if (!CHECK(ok)) std::printf("    case: %s\n", c.Get("name")->S.c_str());
    }
}

RS_TEST(pause_hook_sessions) {
    Json v = vectors();
    REQUIRE(v.Get("sessions") != nullptr);
    int with_handler = 0;
    for (const Json& s : v.Get("sessions")->A) {
        // "handler": true runs with a recording game handler that accepts
        // until a handler_refuses step says otherwise.
        const bool recording = s.Has("handler") && s.Get("handler")->B;
        if (recording) ++with_handler;
        bool refuses = false;
        double last_handler_scale = -1.0;
        std::function<bool(double)> handler;
        if (recording) handler = [&](double scale) { last_handler_scale = scale; return !refuses; };
        playtest::TimeCore core(1.0, handler);
        std::vector<Json> held;
        for (const Json& step : s.Get("steps")->A) {
            bool ok = true;
            if (step.Has("handler_refuses")) {
                ok = recording;
                refuses = step.Get("handler_refuses")->B;
            } else if (step.Has("expect_handler_scale")) {
                ok = recording && std::fabs(last_handler_scale - step.Get("expect_handler_scale")->N) < 1e-9;
            } else if (step.Has("frame")) {
                const Json* f = step.Get("frame");
                core.Frame(f->Get("real_ms")->N, f->Has("scaled_ms") ? f->Get("scaled_ms")->N : -1.0);
                for (Json& m : core.Take()) held.push_back(m);
            } else if (step.Has("request")) {
                auto a = core.Handle(*step.Get("request"));
                if (step.Get("expect")->K == Json::Kind::String) ok = !a;
                else if (step.Get("expect")->Has("error"))
                    ok = a && a->Has("error") && same(*a->Get("error")->Get("code"), *step.Get("expect")->Get("error"));
                else ok = a && a->Has("result") && subset(*a->Get("result"), *step.Get("expect")->Get("result"));
            } else if (step.Has("expect_state")) {
                ok = subset(core.State(), *step.Get("expect_state"));
            } else if (step.Has("expect_no_answer")) {
                ok = held.empty();
            } else if (step.Has("expect_answer") || step.Has("expect_notification")) {
                const bool answer = step.Has("expect_answer");
                const Json* want = step.Get(answer ? "expect_answer" : "expect_notification");
                ok = false;
                for (std::size_t i = 0; i < held.size() && !ok; ++i) {
                    const bool match = answer ? (held[i].Has("id") && same(*held[i].Get("id"), *want->Get("id")))
                                              : (held[i].Has("method") && held[i].Get("method")->S == want->Get("method")->S);
                    if (!match) continue;
                    ok = subset(*held[i].Get(answer ? "result" : "params"), *want->Get(answer ? "result" : "params"));
                    held.erase(held.begin() + long(i));
                    if (!ok) break;
                }
            } else if (step.Has("disconnect")) {
                core.DisconnectRunner();
            } else if (step.Has("expect_engine_scale")) {
                ok = std::fabs(core.EngineScale() - step.Get("expect_engine_scale")->N) < 1e-9;
            } else {
                ok = false;
            }
            if (!CHECK(ok)) std::printf("    session: %s, step %s\n", s.Get("name")->S.c_str(), playtest::WriteJson(step).c_str());
        }
    }
    CHECK(with_handler >= 3);
}

RS_TEST(pause_hook_hello_modes) {
    Json v = vectors();
    REQUIRE(v.Get("hello_modes") != nullptr);
    int checked = 0;
    for (const Json& c : v.Get("hello_modes")->Get("cases")->A) {
        if (c.Get("engine_clock")->B) continue;  // plain C++ has no engine clock
        ++checked;
        const playtest::HelloMode mode =
            playtest::HelloModeFor(false, c.Get("handler")->B, c.Get("unscaled_time_stops")->B);
        // The hello the channel sends for this mode.
        std::vector<std::string> sent;
        playtest::Channel ch(std::string(64, 'a'), "run_1", std::string(64, 'b'), std::make_shared<playtest::TimeCore>(),
                             [&](const std::string& l) { sent.push_back(l); });
        ch.SayHello("cpp", "test", "host", mode.PauseMode, mode.Unscaled, mode.Capable);
        auto hello = playtest::ParseJson(sent.back().substr(0, sent.back().size() - 1));
        REQUIRE(hello.has_value());
        const Json* p = hello->Get("params");
        const Json* expect = c.Get("expect");
        const bool ok = p->Get("pause_mode")->S == expect->Get("pause_mode")->S &&
                        p->Get("unscaled_time")->S == expect->Get("unscaled_time")->S &&
                        same(*p->Get("capabilities"), *expect->Get("capabilities"));
        if (!CHECK(ok)) std::printf("    case: %s\n", c.Get("name")->S.c_str());
    }
    CHECK_EQ(checked, 4);
}

RS_TEST(pause_hook_watchdog_ends_a_pause_when_the_handler_throws) {
    bool throws = false;
    int calls = 0;
    playtest::TimeCore core(1.0, [&](double) -> bool {
        ++calls;
        if (throws) throw std::runtime_error("game handler failed");
        return true;
    });
    REQUIRE(core.Handle(*playtest::ParseJson("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"pause\",\"params\":{\"timeout_ms\":1000}}"))->Has("result"));
    throws = true;
    // A runner's request the handler fails keeps the old rule: -32000, still paused.
    auto a = core.Handle(*playtest::ParseJson("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resume\"}"));
    CHECK(a && a->Has("error") && a->Get("error")->Get("code")->N == -32000.0 && core.Paused);
    calls = 0;
    core.Frame(1000);
    auto out = core.Take();
    REQUIRE(out.size() == 1);
    CHECK_EQ(out[0].Get("method")->S, std::string("auto_resumed"));
    CHECK(out[0].Get("params")->Get("handler_refused")->B);
    CHECK_EQ(calls, 1);  // asked once, no retry
    CHECK(!core.Paused && core.EngineScale() == 1.0);
    core.Frame(1000);
    CHECK(core.Take().empty() && calls == 1);
    // A lost runner resumes even when the handler fails.
    throws = false;
    REQUIRE(core.Handle(*playtest::ParseJson(kPause))->Has("result"));
    throws = true;
    core.DisconnectRunner();
    CHECK(!core.Paused && core.EngineScale() == 1.0);
}

RS_TEST(pause_hook_watchdog_without_handler_says_not_refused) {
    playtest::TimeCore core;
    REQUIRE(core.Handle(*playtest::ParseJson("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"pause\",\"params\":{\"timeout_ms\":1000}}"))->Has("result"));
    core.Frame(1000);
    auto out = core.Take();
    REQUIRE(out.size() == 1);
    const Json* refused = out[0].Get("params")->Get("handler_refused");
    CHECK(refused && refused->K == Json::Kind::Bool && !refused->B);
}

RS_TEST(pause_hook_handler_refusal_changes_nothing) {
    double engine = 1.0;
    bool allow = false;
    playtest::TimeCore core(1.0, [&](double s) {
        if (!allow) return false;
        engine = s;
        return true;
    });
    auto a = core.Handle(*playtest::ParseJson(kPause));
    REQUIRE(a && a->Has("error"));
    CHECK_EQ(a->Get("error")->Get("code")->N, -32000.0);
    CHECK(!core.Paused);
    allow = true;
    a = core.Handle(*playtest::ParseJson(kPause));
    CHECK(a && a->Has("result") && core.Paused && engine == 0.0);
    // Integral floats are integers.
    a = core.Handle(*playtest::ParseJson("{\"jsonrpc\":\"2.0\",\"id\":2.0,\"method\":\"pause\",\"params\":{\"timeout_ms\":1000.0}}"));
    CHECK(a && a->Has("result"));
}

RS_TEST(pause_hook_handshake_proofs) {
    Json v = vectors();
    const Json* hs = v.Get("handshake");
    REQUIRE(hs != nullptr);
    for (const Json& p : hs->Get("proofs")->A)
        CHECK_EQ(playtest::Proof(p.Get("nonce")->S, p.Get("label")->S, p.Get("challenge")->S), p.Get("proof")->S);
    std::string a = playtest::NewChallenge(), b = playtest::NewChallenge();
    CHECK(a != b && playtest::IsHex64(a) && playtest::IsHex64(b));
    Json upper = Json::Str(std::string(64, 'A'));
    CHECK(!playtest::SameHex(&upper, std::string(64, 'A')));
}

RS_TEST(pause_hook_handshake_game_side) {
    Json v = vectors();
    const Json* g = v.Get("handshake")->Get("game");
    REQUIRE(g != nullptr);
    const std::string nonce = g->Get("nonce")->S, gc = g->Get("game_challenge")->S;
    const Json& accept = *g->Get("accept");
    CHECK_EQ(playtest::VerifyRunnerAnswer(*accept.Get("answer"), nonce, gc), accept.Get("game_proof")->S);

    // The whole line protocol, with a capable game.
    {
        std::vector<std::string> sent;
        double engine = 1.0;
        auto core = std::make_shared<playtest::TimeCore>(1.0, [&](double s) { engine = s; return true; });
        playtest::Channel ch(nonce, g->Get("run_id")->S, gc, core, [&](const std::string& l) { sent.push_back(l); });
        ch.SayHello("cpp", "test", "host", "callback", "keeps_running");
        auto hello = playtest::ParseJson(sent.back().substr(0, sent.back().size() - 1));
        REQUIRE(hello.has_value());
        CHECK(sent.back().find(nonce) == std::string::npos);
        CHECK_EQ(hello->Get("params")->Get("game_challenge")->S, gc);
        CHECK_EQ(hello->Get("params")->Get("capabilities")->A.size(), std::size_t(5));
        ch.Receive(playtest::WriteJson(*accept.Get("answer")) + "\n");
        CHECK(ch.Authenticated);
        CHECK(sent.back().find(accept.Get("game_proof")->S) != std::string::npos);
        CHECK(sent.back().find("\"hello_proof\"") != std::string::npos);
        ch.Receive(std::string(kPause) + "\n");
        ch.Tick(16, 16);
        CHECK(engine == 0.0 && core->Paused);
        ch.Receive("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"advance\",\"params\":{\"ms\":50}}\n");
        for (int i = 0; i < 5; ++i) ch.Tick(20, 20 * engine);
        CHECK(engine == 0.0 && core->ClockMs >= 50.0);
        ch.Receive(std::string(playtest::MaxLineBytes + 1, ' '));
        CHECK(ch.Closed && engine == 1.0 && !core->Paused);
    }
    // A hello without a handler advertises nothing.
    {
        std::vector<std::string> sent;
        auto core = std::make_shared<playtest::TimeCore>();
        playtest::Channel ch(nonce, "run_1", gc, core, [&](const std::string& l) { sent.push_back(l); });
        ch.SayHello("cpp", "test", "host", "none", "unknown", false);
        auto hello = playtest::ParseJson(sent.back().substr(0, sent.back().size() - 1));
        REQUIRE(hello.has_value());
        CHECK(hello->Get("params")->Get("capabilities")->A.empty());
    }

    // Every refused answer closes, resumes and obeys nothing after it.
    std::vector<std::string> refused;
    for (const Json& r : g->Get("rejects")->A) refused.push_back(r.Get("line")->S);
    REQUIRE(refused.size() >= 10);
    Json replay = *accept.Get("answer");
    replay["result"]["runner_challenge"] = Json::Str(gc);
    refused.push_back(playtest::WriteJson(replay));
    refused.push_back(kPause);  // a command before the runner proved itself
    refused.push_back("\xff\xfe");
    for (const std::string& line : refused) {
        double engine = 1.0;
        auto core = std::make_shared<playtest::TimeCore>(1.0, [&](double s) { engine = s; return true; });
        playtest::Channel ch(nonce, "run_1", gc, core, [](const std::string&) {});
        ch.SayHello("cpp", "test", "host", "callback", "keeps_running");
        ch.Receive(line + "\n" + kPause + "\n");
        ch.Tick(16, 16);
        if (!CHECK(ch.Closed && !ch.Authenticated && engine == 1.0 && !core->Paused))
            std::printf("    refused line: %.60s\n", line.c_str());
    }
}

// --- The 3D view (contract section 9, vectors view3d) ---------------------------

namespace {

// A deep comparison: the same keys, the same order of array items, numbers
// within 0.001.
bool deep_same(const Json& a, const Json& b) {
    if (a.K != b.K) return false;
    switch (a.K) {
    case Json::Kind::Number: return std::fabs(a.N - b.N) < 0.001;
    case Json::Kind::Array:
        if (a.A.size() != b.A.size()) return false;
        for (std::size_t i = 0; i < a.A.size(); ++i)
            if (!deep_same(a.A[i], b.A[i])) return false;
        return true;
    case Json::Kind::Object:
        if (a.O.size() != b.O.size()) return false;
        for (const auto& kv : a.O) {
            const Json* v = b.Get(kv.first);
            if (!v || !deep_same(kv.second, *v)) return false;
        }
        return true;
    default: return playtest::WriteJson(a) == playtest::WriteJson(b);
    }
}

// A vectors number: "NaN", "Infinity" and "-Infinity" stand for those numbers.
bool number_of(const Json& j, double& out) {
    if (j.K == Json::Kind::Number) { out = j.N; return true; }
    if (j.K != Json::Kind::String) return false;
    if (j.S == "NaN") { out = std::nan(""); return true; }
    if (j.S == "Infinity") { out = HUGE_VAL; return true; }
    if (j.S == "-Infinity") { out = -HUGE_VAL; return true; }
    return false;
}

bool vec_of(const Json* j, std::array<double, 3>& out) {
    if (!j || j->K != Json::Kind::Array || j->A.size() != 3) return false;
    for (std::size_t i = 0; i < 3; ++i)
        if (!number_of(j->A[i], out[i])) return false;
    return true;
}

// The vectors' view as the game would hand it over. nullopt with
// representable true: no camera, the provider has no view. representable
// false: the input cannot be built at all (a vector of two numbers), which the
// public type rules out; such a row must expect no view.
std::optional<View3d> view_of(const Json* j, bool& representable) {
    representable = true;
    if (!j || !j->IsObj()) return std::nullopt;
    const Json* c = j->Get("camera");
    if (!c || !c->IsObj()) return std::nullopt;
    View3d v;
    if (!vec_of(c->Get("position"), v.camera_position) || !vec_of(c->Get("forward"), v.camera_forward) ||
        !vec_of(c->Get("up"), v.camera_up)) {
        representable = false;
        return std::nullopt;
    }
    v.obstructed = c->Get("obstructed") && c->Get("obstructed")->B;
    if (c->Get("obstructed_by")) v.obstructed_by = c->Get("obstructed_by")->S;
    if (const Json* p = j->Get("player"); p && p->IsObj()) {
        View3dPlayer player;
        player.name = p->Get("name") ? p->Get("name")->S : "";
        if (!vec_of(p->Get("position"), player.position) || !vec_of(p->Get("velocity"), player.velocity)) {
            representable = false;
            return std::nullopt;
        }
        player.grounded = p->Get("grounded") && p->Get("grounded")->B;
        player.against_wall = p->Get("against_wall") && p->Get("against_wall")->B;
        v.player = player;
    }
    if (const Json* w = j->Get("world"); w && w->IsObj()) {
        View3dWorld world;
        if (!vec_of(w->Get("min"), world.min) || !vec_of(w->Get("max"), world.max)) {
            representable = false;
            return std::nullopt;
        }
        v.world = world;
    }
    v.game_paused = j->Get("game_paused") && j->Get("game_paused")->B;
    return v;
}

const Json* view3d_vectors(const Json& v) { return v.Get("view3d"); }

}  // namespace

RS_TEST(pause_hook_view3d_limits) {
    Json v = vectors();
    const Json* limits = view3d_vectors(v) ? view3d_vectors(v)->Get("limits") : nullptr;
    REQUIRE(limits != nullptr);
    CHECK_EQ(limits->Get("max_bytes")->N, double(playtest::View3dMaxBytes));
    CHECK_EQ(limits->Get("max_name_chars")->N, double(playtest::View3dMaxNameChars));
    CHECK_EQ(limits->Get("max_abs")->N, playtest::View3dMaxAbs);
    CHECK_EQ(limits->Get("min_direction_length")->N, playtest::View3dMinDirection);
    CHECK_EQ(limits->Get("decimals")->N, double(playtest::View3dDecimals));
}

RS_TEST(pause_hook_view3d_encode) {
    Json v = vectors();
    REQUIRE(view3d_vectors(v) != nullptr);
    int checked = 0;
    for (const Json& c : view3d_vectors(v)->Get("encode")->A) {
        ++checked;
        bool representable = true;
        const std::optional<View3d> view = view_of(c.Get("view"), representable);
        const Json* expect = c.Get("expect");
        bool ok;
        if (!representable) {
            ok = expect->K == Json::Kind::Null;  // the type cannot carry it; the row must be no view
        } else {
            const std::optional<Json> got = playtest::EncodeView3d(view);
            ok = expect->K == Json::Kind::Null ? !got : (got && deep_same(*got, *expect));
            // Never NaN, infinity or -0 on the wire, and it reads back as JSON.
            if (got) {
                const std::string text = playtest::WriteJson(*got);
                ok = ok && playtest::ParseJson(text).has_value() && text.find("-0,") == std::string::npos &&
                     text.find("-0]") == std::string::npos && text.find("nan") == std::string::npos &&
                     text.find("inf") == std::string::npos;
            }
        }
        if (!CHECK(ok)) std::printf("    case: %s\n", c.Get("name")->S.c_str());
    }
    CHECK(checked >= 20);
}

RS_TEST(pause_hook_view3d_requests) {
    Json v = vectors();
    REQUIRE(view3d_vectors(v) != nullptr);
    int checked = 0;
    for (const Json& c : view3d_vectors(v)->Get("requests")->A) {
        ++checked;
        playtest::TimeCore core;
        const std::string provider = c.Get("provider")->S;
        bool representable = true;
        const std::optional<View3d> view = view_of(c.Get("view"), representable);
        REQUIRE(representable);
        int calls = 0;
        if (provider == "view") core.ViewProvider = [&] { ++calls; return view; };
        else if (provider == "no_view") core.ViewProvider = [&] { ++calls; return std::optional<View3d>(); };
        else if (provider == "throws")
            core.ViewProvider = [&]() -> std::optional<View3d> { ++calls; throw std::runtime_error("no camera yet"); };
        if (c.Get("start")->S == "paused")
            core.Handle(*playtest::ParseJson("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"pause\",\"params\":{\"timeout_ms\":1000}}"));
        const Json before = core.State();
        // A state request re-arms the watchdog: 900 ms, the request, 900 ms more stays paused.
        core.Frame(900);
        auto answer = core.Handle(*c.Get("request"));
        const Json* expect = c.Get("expect");
        bool ok;
        if (expect->Has("error")) {
            ok = answer && answer->Has("error") && same(*answer->Get("error")->Get("code"), *expect->Get("error")) &&
                 subset(core.State(), *expect->Get("after")) && core.Paused == before.Get("paused")->B &&
                 core.Scale == before.Get("scale")->N && calls == 0;
        } else {
            const Json* result = answer && answer->Has("result") ? answer->Get("result") : nullptr;
            ok = result && subset(*result, *expect->Get("result"));
            if (expect->Has("no_view3d")) ok = ok && !result->Has("view3d");
            if (expect->Has("view3d")) ok = ok && result->Has("view3d") && deep_same(*result->Get("view3d"), *expect->Get("view3d"));
            if (ok && core.Paused) {
                core.Frame(900);
                ok = core.Paused && core.Take().empty();
            }
        }
        if (!CHECK(ok)) std::printf("    case: %s\n", c.Get("name")->S.c_str());
    }
    CHECK(checked >= 10);
}

RS_TEST(pause_hook_view3d_hello) {
    Json v = vectors();
    REQUIRE(view3d_vectors(v) != nullptr);
    int checked = 0;
    for (const Json& c : view3d_vectors(v)->Get("hello")->A) {
        if (c.Get("engine_clock")->B) continue;  // plain C++ has no engine clock
        ++checked;
        const playtest::HelloMode mode = playtest::HelloModeFor(false, c.Get("handler")->B, false, c.Get("view3d")->B);
        std::vector<std::string> sent;
        playtest::Channel ch(std::string(64, 'a'), "run_1", std::string(64, 'b'), std::make_shared<playtest::TimeCore>(),
                             [&](const std::string& l) { sent.push_back(l); });
        ch.SayHello("cpp", "test", "host", mode.PauseMode, mode.Unscaled, mode.Capable, mode.OfferView3d);
        auto hello = playtest::ParseJson(sent.back().substr(0, sent.back().size() - 1));
        REQUIRE(hello.has_value());
        const bool ok = deep_same(*hello->Get("params")->Get("capabilities"), *c.Get("expect")->Get("capabilities"));
        if (!CHECK(ok)) std::printf("    case: %s\n", c.Get("name")->S.c_str());
    }
    CHECK_EQ(checked, 3);
}

RS_TEST(pause_hook_view3d_names_and_numbers) {
    // 70 two-byte characters are cut to 64 whole ones; a stray byte and DEL are dropped.
    std::string name;
    for (int i = 0; i < 70; ++i) name += "\xc3\xa9";
    std::string cut = playtest::CleanName(name);
    CHECK_EQ(cut.size(), std::size_t(128));
    CHECK_EQ(playtest::CleanName("Wa\x7fll\xff_3\xe2\x82"), std::string("Wall_3"));
    CHECK_EQ(playtest::CleanName(std::string(100, '\x01')), std::string());
    // A four-byte character at the limit stays whole.
    std::string emoji = std::string(63, 'x') + "\xf0\x9f\x90\xa6" + "yy";
    CHECK_EQ(playtest::CleanName(emoji), std::string(63, 'x') + "\xf0\x9f\x90\xa6");

    View3d view;
    view.camera_position = {-0.0004, 1.7, 1.0005};
    view.camera_forward = {0, 0, -1};
    view.camera_up = {0, 1, 0};
    view.obstructed = true;
    view.obstructed_by = "\t";
    auto encoded = playtest::EncodeView3d(view);
    REQUIRE(encoded.has_value());
    const std::string text = playtest::WriteJson(*encoded);
    CHECK(text.find("\"position\":[0,1.7,") != std::string::npos);  // no -0, and 1.7 is written short
    CHECK(text.find("obstructed_by") == std::string::npos);
    CHECK(text.find("player") == std::string::npos && text.find("world") == std::string::npos);
    CHECK(text.find("\"game_paused\":false") != std::string::npos);
    // Exactly the limit is still a view.
    view.camera_position = {1000000, -1000000, 0};
    CHECK(playtest::EncodeView3d(view).has_value());
    view.camera_up = {0, 0.0000009, 0};
    CHECK(!playtest::EncodeView3d(view).has_value());
    CHECK(!playtest::EncodeView3d(std::nullopt).has_value());
    // JSON never carries NaN or infinity, whatever reaches the writer.
    CHECK_EQ(playtest::WriteJson(Json::Num(std::nan(""))), std::string("null"));
    CHECK_EQ(playtest::WriteJson(Json::Num(0.1)), std::string("0.1"));
}

RS_TEST(pause_hook_view3d_public_api) {
    // Inactive: registering and clearing a provider is harmless.
    PlaytestControlOptions options;
    options.playtest_control = false;
    PlaytestControl off(options);
    off.set_view_provider([] { return std::optional<View3d>(View3d{}); });
    off.set_view_provider(nullptr);
    off.tick(16);
    CHECK(off.closed());
}

RS_TEST(pause_hook_inactive_without_environment) {
    PlaytestControlOptions options;
    options.playtest_control = false;
    PlaytestControl off(options);
    CHECK(!off.active());
    off.tick(16);
    CHECK_EQ(off.time_scale(), 1.0);
    CHECK(off.closed());
}

#if !defined(_WIN32)

namespace {

// A tiny runner: listens on 127.0.0.1, answers the hello, then runs a script.
struct FakeRunner {
    int listener = -1;
    int port = 0;
    std::string nonce;

    FakeRunner() {
        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        ::listen(listener, 1);
        socklen_t len = sizeof addr;
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len);
        port = ntohs(addr.sin_port);
        nonce = detail::random_hex(32);
    }
    ~FakeRunner() { ::close(listener); }

    std::string control() const { return "tcp://127.0.0.1:" + std::to_string(port) + "/" + nonce; }

    static bool read_line(int fd, std::string& buffer, std::string& line) {
        for (;;) {
            auto end = buffer.find('\n');
            if (end != std::string::npos) {
                line = buffer.substr(0, end);
                buffer.erase(0, end + 1);
                return true;
            }
            char chunk[4096];
            auto got = ::recv(fd, chunk, sizeof chunk, 0);
            if (got <= 0) return false;
            buffer.append(chunk, std::size_t(got));
        }
    }
    static void write_line(int fd, const std::string& line) {
        std::string out = line + "\n";
        ::send(fd, out.data(), out.size(), 0);
    }
};

void set_env(const std::string& control) {
    ::setenv("RAVENSIGHT_PLAYTEST_CONTROL", control.c_str(), 1);
    ::setenv("RAVENSIGHT_PLAYTEST_TOKEN", "pt_test", 1);
    ::setenv("RAVENSIGHT_PLAYTEST_RUN_ID", "run_loop", 1);
}

void clear_env() {
    ::unsetenv("RAVENSIGHT_PLAYTEST_CONTROL");
    ::unsetenv("RAVENSIGHT_PLAYTEST_TOKEN");
    ::unsetenv("RAVENSIGHT_PLAYTEST_RUN_ID");
}

// Ticks the game until done() or the deadline.
template <typename Done>
bool tick_until(PlaytestControl& game, Done done, int limit_ms = 5000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(limit_ms);
    while (std::chrono::steady_clock::now() < end) {
        game.tick(10.0);
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

}  // namespace

RS_TEST(pause_hook_loopback_pause_and_advance) {
    FakeRunner runner;
    set_env(runner.control());
    PlaytestControl game;
    clear_env();
    REQUIRE(game.active());
    std::vector<double> applied;
    game.set_time_handler([&](double s) { applied.push_back(s); return true; });
    game.set_view_provider([] {
        View3d view;
        view.camera_position = {0, 1.7, 4};
        view.camera_forward = {0, 0, -2};
        view.camera_up = {0, 1, 0};
        view.player = View3dPlayer{"Player", {0, 0.9, 4}, {0, 0, -3.5}, true, false};
        return std::optional<View3d>(view);
    });

    std::atomic<int> stage{0};
    std::string hello_line, pause_answer, advance_answer, view_answer;
    bool proof_ok = false;
    std::thread thread([&] {
        int fd = ::accept(runner.listener, nullptr, nullptr);
        timeval tv{5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        std::string buffer, line;
        if (!FakeRunner::read_line(fd, buffer, hello_line)) { ::close(fd); stage = -1; return; }
        auto hello = playtest::ParseJson(hello_line);
        const std::string gc = hello ? hello->Get("params")->Get("game_challenge")->S : "";
        const std::string rc = detail::random_hex(32);
        Json answer = Json::Obj();
        answer["jsonrpc"] = Json::Str("2.0");
        answer["id"] = Json::Num(0);
        answer["result"]["protocol"] = Json::Num(1);
        answer["result"]["runner_proof"] = Json::Str(playtest::Proof(runner.nonce, "runner", gc));
        answer["result"]["runner_challenge"] = Json::Str(rc);
        FakeRunner::write_line(fd, playtest::WriteJson(answer));
        if (FakeRunner::read_line(fd, buffer, line)) {
            auto m = playtest::ParseJson(line);
            proof_ok = m && m->Get("params") && m->Get("params")->Get("game_proof") &&
                       m->Get("params")->Get("game_proof")->S == playtest::Proof(runner.nonce, "game", rc);
        }
        FakeRunner::write_line(fd, kPause);
        FakeRunner::read_line(fd, buffer, pause_answer);
        FakeRunner::write_line(fd, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"advance\",\"params\":{\"ms\":100}}");
        FakeRunner::read_line(fd, buffer, advance_answer);
        FakeRunner::write_line(fd, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"state\",\"params\":{\"view3d\":true}}");
        FakeRunner::read_line(fd, buffer, view_answer);
        stage = 1;
        while (stage.load() == 1) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        ::close(fd);  // the runner goes away
    });
    CHECK(tick_until(game, [&] { return stage.load() != 0; }));
    CHECK(proof_ok);
    CHECK(game.authenticated());
    CHECK(hello_line.find(runner.nonce) == std::string::npos);
    CHECK(hello_line.find("\"pause_mode\":\"callback\"") != std::string::npos);
    CHECK(hello_line.find("\"advance\"") != std::string::npos);
    CHECK(hello_line.find("\"state\",\"view3d\"]") != std::string::npos);
    auto view = playtest::ParseJson(view_answer);
    const Json* view3d = view && view->Get("result") ? view->Get("result")->Get("view3d") : nullptr;
    CHECK(view3d && view3d->Get("camera") && view3d->Get("camera")->Get("forward")->A[2].N == -1.0 &&
          view3d->Get("player")->Get("name")->S == "Player" && !view3d->Has("world"));
    CHECK(pause_answer.find("\"paused\":true") != std::string::npos);
    auto adv = playtest::ParseJson(advance_answer);
    CHECK(adv && adv->Get("result") && adv->Get("result")->Get("advanced_ms") &&
          adv->Get("result")->Get("advanced_ms")->N >= 100.0);
    CHECK_EQ(game.time_scale(), 0.0);  // advance parks the game again
    stage = 2;
    CHECK(tick_until(game, [&] { return game.closed(); }));
    thread.join();
    CHECK_EQ(game.time_scale(), 1.0);  // a lost runner resumes the game
    REQUIRE(!applied.empty());
    CHECK_EQ(applied.front(), 0.0);
    CHECK_EQ(applied.back(), 1.0);
}

RS_TEST(pause_hook_loopback_bad_proof_closes) {
    FakeRunner runner;
    set_env(runner.control());
    PlaytestControl game;
    clear_env();
    REQUIRE(game.active());
    std::vector<double> applied;
    game.set_time_handler([&](double s) { applied.push_back(s); return true; });
    std::atomic<bool> saw_close{false};
    std::thread thread([&] {
        int fd = ::accept(runner.listener, nullptr, nullptr);
        timeval tv{5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        std::string buffer, line;
        FakeRunner::read_line(fd, buffer, line);
        // A runner that does not hold the nonce guesses a proof, then commands.
        FakeRunner::write_line(fd, "{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"protocol\":1,\"runner_proof\":\"" +
                                       std::string(64, '0') + "\",\"runner_challenge\":\"" + detail::random_hex(32) + "\"}}");
        FakeRunner::write_line(fd, kPause);
        char c;
        saw_close = ::recv(fd, &c, 1, 0) <= 0;  // a close (or a reset)
        ::close(fd);
    });
    CHECK(tick_until(game, [&] { return game.closed(); }));
    thread.join();
    CHECK(saw_close.load());
    CHECK(!game.authenticated());
    CHECK(applied.empty());
    CHECK_EQ(game.time_scale(), 1.0);
}

RS_TEST(pause_hook_loopback_no_runner_gives_up) {
    // Nothing listens: 40 attempts 250 ms apart, then never again.
    FakeRunner runner;
    const std::string control = runner.control();
    ::close(runner.listener);
    runner.listener = ::socket(AF_INET, SOCK_STREAM, 0);
    set_env(control);
    PlaytestControl game;
    clear_env();
    REQUIRE(game.active());
    auto start = std::chrono::steady_clock::now();
    CHECK(tick_until(game, [&] { return game.closed(); }, 15000));
    auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    CHECK(took >= 9000);
    CHECK_EQ(game.time_scale(), 1.0);
}

#endif
