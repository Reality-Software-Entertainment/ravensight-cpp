// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// Sampled positions (Level heatmaps): Client::sample_positions driven by
// Client::tick on the game's thread, with the interval from the settings and
// session answers of a fake server. The same contract as ravensight-js.
// No network, no libcurl, nothing near the production API.

#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ravensight/client.hpp"
#include "temp_dirs.hpp"
#include "test_runner.hpp"

using namespace ravensight;

namespace {

bool ends_with(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

Response reply(long status, const std::string& body) {
    Response response;
    response.status = status;
    response.body = body;
    return response;
}

/// Answers like the API. The positionSampling objects given on /settings and
/// /session can be changed between requests (empty leaves the key out).
class PositionFake : public Transport {
public:
    PositionFake(std::string settings, std::string session)
        : settings_(std::move(settings)), session_(std::move(session)) {}

    Response send(const Request& request) override {
        std::lock_guard<std::mutex> lock(mutex_);
        requests_.push_back(request);
        if (ends_with(request.url, "/settings")) {
            return reply(200, "{\"trackingEnabled\":true" + field(settings_) + "}");
        }
        if (ends_with(request.url, "/session")) {
            ++sessions_;
            return reply(201, "{\"token\":\"st_test_" + std::to_string(sessions_) +
                                  "\",\"expiresIn\":86400" + field(session_) + "}");
        }
        if (ends_with(request.url, "/track/batch")) {
            return reply(202, "{}");
        }
        return reply(404, "{}");
    }

    void set_session_answer(std::string answer) {
        std::lock_guard<std::mutex> lock(mutex_);
        session_ = std::move(answer);
    }

    /// Every delivered rs_position event's data, in order.
    std::vector<json::Value> positions() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<json::Value> out;
        for (const Request& r : requests_) {
            if (!ends_with(r.url, "/track/batch")) continue;
            const json::Value body = json::Value::parse(r.body);
            const json::Value* list = body.find("events");
            for (std::size_t i = 0; list != nullptr && i < list->size(); ++i) {
                const json::Value& e = list->at(i);
                if (e.get_string("event", "") != "rs_position") continue;
                const json::Value* data = e.find("data");
                out.push_back(data ? *data : json::Value());
            }
        }
        return out;
    }

private:
    static std::string field(const std::string& answer) {
        return answer.empty() ? "" : ",\"positionSampling\":" + answer;
    }

    std::string settings_;
    std::string session_;
    int sessions_ = 0;
    mutable std::mutex mutex_;
    std::vector<Request> requests_;
};

class Proxy : public Transport {
public:
    explicit Proxy(std::shared_ptr<PositionFake> inner) : inner_(std::move(inner)) {}
    Response send(const Request& request) override { return inner_->send(request); }

private:
    std::shared_ptr<PositionFake> inner_;
};

/// Collects warnings from the log sink (called on the worker thread).
struct Logs {
    std::mutex mutex;
    std::vector<std::string> lines;
    int count_containing(const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex);
        int n = 0;
        for (const std::string& line : lines) n += line.find(text) != std::string::npos ? 1 : 0;
        return n;
    }
};

Config position_config(std::shared_ptr<Logs> logs = nullptr) {
    Config config;
    config.ingest_key = "gt_live_test_key";
    config.api_url = "https://api.example.test";
    config.platform = "test";
    config.storage_dir = rstest::make_temp_dir("ravensight-pos-");
    config.flush_interval_seconds = 3600.0; // flush_and_wait and shutdown only
    config.track_lifecycle_events = false;
    config.error_capture = false;
    if (logs) {
        config.log = [logs](const std::string& line) {
            std::lock_guard<std::mutex> lock(logs->mutex);
            logs->lines.push_back(line);
        };
    } else {
        config.log = [](const std::string&) {};
    }
    return config;
}

const char* const every5 = "{\"intervalSeconds\":5}";
const char* const every2 = "{\"intervalSeconds\":2}";
const char* const every10 = "{\"intervalSeconds\":10}";

/// Opens a session (a flush with something queued runs the settings check
/// and POST /session on the worker) and waits for it.
void open_session(Client& client) {
    client.track("warmup");
    client.flush_and_wait(3.0);
}

/// A getter that counts its calls and returns a fixed position.
struct Getter {
    std::shared_ptr<int> calls = std::make_shared<int>(0);
    PositionGetter fn(std::optional<Position> value = Position{12.5, -3.0, "forest_1"}) {
        auto c = calls;
        return [c, value]() -> std::optional<Position> {
            ++*c;
            return value;
        };
    }
};

} // namespace

RS_TEST(position_sampling_is_off_by_default) {
    auto fake = std::make_shared<PositionFake>("", "");
    Getter g;
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        open_session(client);
        CHECK(client.sample_positions(g.fn()));
        CHECK_EQ(client.position_sample_interval(), 0);
        CHECK(!client.is_sampling_positions());
        for (int i = 0; i < 20; ++i) client.tick(5.0);
        client.flush_and_wait(3.0);
    }
    CHECK_EQ(*g.calls, 0);
    CHECK(fake->positions().empty());
}

RS_TEST(position_sampling_turns_on_from_the_session_answer_and_sends_the_exact_event) {
    auto fake = std::make_shared<PositionFake>("", every5);
    Getter g;
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        open_session(client);
        CHECK_EQ(client.position_sample_interval(), 5);
        CHECK(client.sample_positions(g.fn()));
        CHECK(client.is_sampling_positions());
        client.tick(4.9);
        CHECK_EQ(*g.calls, 0);
        client.tick(0.1);
        CHECK_EQ(*g.calls, 1);
        client.tick(30.0); // one long frame: one sample, no catch up
        CHECK_EQ(*g.calls, 2);
        client.flush_and_wait(3.0);
    }
    const auto samples = fake->positions();
    REQUIRE(samples.size() == std::size_t(2));
    const json::Value& data = samples[0];
    CHECK_EQ(data.get_string("rs_kind", ""), std::string("position"));
    double x = 0.0;
    double y = 0.0;
    CHECK(data.get_number("rs_x", x));
    CHECK(data.get_number("rs_y", y));
    CHECK_EQ(x, 12.5);
    CHECK_EQ(y, -3.0);
    CHECK_EQ(data.get_string("level", ""), std::string("forest_1"));
    CHECK(!data.get_string("rs_event_id", "").empty());
    // Exactly the contract's keys plus the event id.
    CHECK_EQ(data.members().size(), std::size_t(5));
}

RS_TEST(position_sampling_reads_the_settings_answer) {
    auto fake = std::make_shared<PositionFake>(every2, "");
    Getter g;
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        client.flush_and_wait(3.0); // the settings check only
        CHECK_EQ(client.position_sample_interval(), 2);
        client.sample_positions(g.fn());
        client.tick(2.0);
        CHECK_EQ(*g.calls, 1);
    }
}

RS_TEST(a_changed_answer_restarts_the_interval_and_zero_stops) {
    auto fake = std::make_shared<PositionFake>(every5, every10);
    Getter g;
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        client.flush_and_wait(3.0); // settings: every 5 seconds
        CHECK_EQ(client.position_sample_interval(), 5);
        client.sample_positions(g.fn());
        client.tick(3.0);
        open_session(client); // session: every 10 seconds, the wait starts again
        CHECK_EQ(client.position_sample_interval(), 10);
        client.tick(3.0); // 6 seconds since start: would have sampled at 5
        CHECK_EQ(*g.calls, 0);
        client.tick(6.9);
        CHECK_EQ(*g.calls, 0);
        client.tick(0.1);
        CHECK_EQ(*g.calls, 1);

        fake->set_session_answer("{\"intervalSeconds\":0}");
        client.reset_device_id(); // drops the session; the next flush opens one
        open_session(client);
        CHECK_EQ(client.position_sample_interval(), 0);
        CHECK(!client.is_sampling_positions());
        for (int i = 0; i < 10; ++i) client.tick(10.0);
        CHECK_EQ(*g.calls, 1);
    }
}

RS_TEST(an_interval_of_one_second_or_any_other_value_is_off) {
    for (const char* answer : {"{\"intervalSeconds\":1}", "{\"intervalSeconds\":3}",
                               "{\"intervalSeconds\":\"5\"}", "{\"intervalSeconds\":5.5}", "5", "null"}) {
        auto fake = std::make_shared<PositionFake>(answer, answer);
        Getter g;
        {
            Client client(position_config(), std::make_unique<Proxy>(fake));
            open_session(client);
            CHECK_EQ(client.position_sample_interval(), 0);
            client.sample_positions(g.fn());
            for (int i = 0; i < 10; ++i) client.tick(1.0);
        }
        CHECK_EQ(*g.calls, 0);
    }
}

RS_TEST(at_most_3600_samples_a_session_and_a_new_session_starts_again) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    Getter g;
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        open_session(client);
        client.sample_positions(g.fn());
        for (int i = 0; i < max_position_samples + 50; ++i) client.tick(2.0);
        CHECK_EQ(*g.calls, max_position_samples);
        client.flush_and_wait(5.0);
        client.reset_device_id();
        open_session(client);
        client.tick(2.0);
        CHECK_EQ(*g.calls, max_position_samples + 1);
    }
}

RS_TEST(no_samples_before_the_players_consent) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    Getter g;
    Config config = position_config();
    config.consent = Consent::opt_in;
    {
        Client client(config, std::make_unique<Proxy>(fake));
        client.sample_positions(g.fn());
        for (int i = 0; i < 5; ++i) client.tick(2.0);
        client.flush_and_wait(1.0);
    }
    CHECK_EQ(*g.calls, 0);
    CHECK(fake->positions().empty());
}

RS_TEST(no_samples_without_a_key) {
    Getter g;
    Config config = position_config();
    config.ingest_key.clear();
    config.optional = true;
    Client client(config);
    CHECK(!client.sample_positions(g.fn()));
    for (int i = 0; i < 5; ++i) client.tick(60.0);
    CHECK_EQ(*g.calls, 0);
}

RS_TEST(no_samples_while_the_client_is_not_collecting) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    Getter g;
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        open_session(client);
        client.sample_positions(g.fn());
        client.set_enabled(false);
        for (int i = 0; i < 5; ++i) client.tick(2.0);
        CHECK_EQ(*g.calls, 0);
        client.set_enabled(true);
        client.set_tracking_enabled(false); // the player's opt-out
        for (int i = 0; i < 5; ++i) client.tick(2.0);
        CHECK_EQ(*g.calls, 0);
        client.set_tracking_enabled(true);
        client.tick(2.0);
        CHECK_EQ(*g.calls, 1);
    }
}

RS_TEST(no_samples_while_backgrounded) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    Getter g;
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        open_session(client);
        client.sample_positions(g.fn());
        client.set_backgrounded(true);
        for (int i = 0; i < 5; ++i) client.tick(2.0);
        CHECK_EQ(*g.calls, 0);
        client.set_backgrounded(false);
        client.tick(2.0);
        CHECK_EQ(*g.calls, 1);
    }
}

RS_TEST(an_empty_getter_is_refused_and_nullopt_sends_nothing) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    auto logs = std::make_shared<Logs>();
    Getter g;
    {
        Client client(position_config(logs), std::make_unique<Proxy>(fake));
        open_session(client);
        CHECK(!client.sample_positions(PositionGetter()));
        CHECK(!client.is_sampling_positions());
        CHECK(client.sample_positions(g.fn(std::nullopt)));
        for (int i = 0; i < 3; ++i) client.tick(2.0);
        client.flush_and_wait(3.0);
    }
    CHECK_EQ(*g.calls, 3);
    CHECK(fake->positions().empty());
    CHECK_EQ(logs->count_containing("sample_positions"), 0);
}

RS_TEST(a_throwing_getter_sends_nothing_warns_once_and_never_crashes) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    auto logs = std::make_shared<Logs>();
    int calls = 0;
    {
        Client client(position_config(logs), std::make_unique<Proxy>(fake));
        open_session(client);
        client.sample_positions([&calls]() -> std::optional<Position> {
            ++calls;
            throw std::runtime_error("player is gone");
        });
        for (int i = 0; i < 4; ++i) client.tick(2.0);
        CHECK(client.track("still_works"));
        client.flush_and_wait(3.0);
    }
    CHECK_EQ(calls, 4);
    CHECK(fake->positions().empty());
    CHECK_EQ(logs->count_containing("sample_positions: the getter threw"), 1);
}

RS_TEST(a_bad_position_sends_nothing_and_warns_once) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    auto logs = std::make_shared<Logs>();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    std::vector<Position> bad{{nan, 1.0, "a"}, {1.0, inf, "a"}, {1.0, 2.0, ""}, {1.0, 2.0, "  "}};
    std::size_t next = 0;
    {
        Client client(position_config(logs), std::make_unique<Proxy>(fake));
        open_session(client);
        client.sample_positions([&]() -> std::optional<Position> { return bad[next++ % bad.size()]; });
        for (std::size_t i = 0; i < bad.size(); ++i) client.tick(2.0);
        client.flush_and_wait(3.0);
    }
    CHECK_EQ(next, bad.size());
    CHECK(fake->positions().empty());
    CHECK_EQ(logs->count_containing("sample_positions: the getter must return"), 1);
}

RS_TEST(the_getter_runs_on_the_thread_that_calls_tick) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    std::thread::id seen;
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        open_session(client);
        client.sample_positions([&seen]() -> std::optional<Position> {
            seen = std::this_thread::get_id();
            return Position{1.0, 2.0, "hub"};
        });
        client.tick(2.0);
    }
    CHECK(seen == std::this_thread::get_id());
}

RS_TEST(the_getter_may_call_back_into_the_client) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    {
        Client client(position_config(), std::make_unique<Proxy>(fake));
        open_session(client);
        Client* self = &client;
        client.sample_positions([self]() -> std::optional<Position> {
            self->track("inside_getter"); // no deadlock: the getter runs without the lock
            return Position{1.0, 2.0, "hub"};
        });
        client.tick(2.0);
        client.flush_and_wait(3.0);
    }
    CHECK_EQ(fake->positions().size(), std::size_t(1));
}

RS_TEST(stop_and_shutdown_stop_sampling) {
    auto fake = std::make_shared<PositionFake>(every2, every2);
    Getter g;
    Client client(position_config(), std::make_unique<Proxy>(fake));
    open_session(client);
    client.sample_positions(g.fn());
    client.stop_sampling_positions();
    CHECK(!client.is_sampling_positions());
    client.tick(2.0);
    CHECK_EQ(*g.calls, 0);
    client.sample_positions(g.fn());
    client.tick(2.0);
    CHECK_EQ(*g.calls, 1);
    client.shutdown();
    CHECK(!client.is_sampling_positions());
    client.tick(2.0);
    CHECK_EQ(*g.calls, 1);
    CHECK(!client.sample_positions(g.fn()));
}
