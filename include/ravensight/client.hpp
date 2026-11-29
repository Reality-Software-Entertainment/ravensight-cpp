// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// The public entry point. One Client per game process: it owns a background
// worker thread that reads the server kill switch, opens the session, runs
// the 5 second flush timer and performs every network request. The public
// methods are thread safe and never block on the network, except the two
// that say so in their name (flush_and_wait, shutdown). Opting out, reading
// and writing the saved device id and opt-out are small local file reads and
// writes on the calling thread.

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ravensight/json.hpp"
#include "ravensight/queue.hpp"
#include "ravensight/transport.hpp"

namespace ravensight {

/// One value in an event payload. Implicitly constructible from strings,
/// integers, floating point values, bools and nullptr, so payloads can be
/// written as brace initializer lists at the call site.
class Field {
public:
    Field(std::nullptr_t) : type_(Type::null) {}
    Field(bool value) : type_(Type::boolean), bool_(value) {}
    Field(int value) : type_(Type::integer), int_(value) {}
    Field(unsigned int value) : type_(Type::integer), int_(static_cast<long long>(value)) {}
    Field(long value) : type_(Type::integer), int_(value) {}
    Field(unsigned long value) : Field(static_cast<unsigned long long>(value)) {}
    Field(long long value) : type_(Type::integer), int_(value) {}
    Field(unsigned long long value);
    Field(float value) : type_(Type::real), double_(static_cast<double>(value)) {}
    Field(double value) : type_(Type::real), double_(value) {}
    Field(const char* value);
    Field(std::string value) : type_(Type::string), string_(std::move(value)) {}

    /// Serializes this value as JSON.
    std::string to_json() const;

private:
    enum class Type { null, boolean, integer, real, string };
    Type type_ = Type::null;
    bool bool_ = false;
    long long int_ = 0;
    double double_ = 0.0;
    std::string string_;
};

/// An event payload: ordered key/value pairs, serialized as a flat JSON
/// object. Example: {{"level", 3}, {"deaths", 2}, {"seconds", 41.7}}.
using EventData = std::vector<std::pair<std::string, Field>>;

/// Serializes an event payload as a JSON object literal.
std::string write_fields(const EventData& data);

/// The six feedback categories the server accepts. Any other non-empty
/// category is refused locally with invalid_category, without a request.
inline constexpr std::array<std::string_view, 6> feedback_categories{
    {"bug", "suggestion", "complaint", "praise", "playtest", "other"}};

/// Why the client is or is not sending. Ok means ready (null in the other
/// SDKs); every other value is one of the shared reason codes.
enum class Status {
    /// Sending normally, or about to (no failure seen).
    ok,
    /// Turned off by Config::enabled, set_enabled(false), the player's
    /// saved opt-out (set_tracking_enabled(false)), or Consent::opt_in with
    /// no yes from the player yet.
    disabled,
    /// The ingest key was refused (401, or a 403 that is not one of the
    /// codes below) by the settings check, the session, a batch, feedback
    /// or suggestions. The run ends: the queue is cleared and nothing more
    /// is sent or retried, not even on an explicit flush().
    invalid_key,
    /// The server kill switch: GET /settings said trackingEnabled false, or
    /// a request answered 403 tracking_disabled. Stops for the run.
    tracking_disabled,
    /// No connection, a timeout or a server error. Retried with backoff.
    offline,
    /// 429, or a 503 with Retry-After. Retried after the server's wait.
    rate_limited,
    /// The session could not be opened, an invalid playtest token, or a
    /// playtest token with no run id (the last two stop for the run).
    session_failed,
    /// The playtest job this run belongs to has finished. Stops for the run.
    playtest_job_closed,
    /// Config::ingest_key was empty: the client is inert for its lifetime
    /// (no files, no requests, no worker thread).
    no_key,
};

/// When the client may start collecting.
enum class Consent {
    /// The default: collecting until the player opts out with
    /// set_tracking_enabled(false), which is saved.
    opt_out,
    /// Nothing at all until the player says yes with
    /// set_tracking_enabled(true): no device id, no settings check, no
    /// session. Events tracked before the yes are dropped. The yes is saved
    /// in the state file.
    opt_in,
};

/// The reason code as text: "disabled", "invalid_key" and so on, or an
/// empty string for Status::ok.
const char* to_string(Status status);

/// What the device reports about itself, sent once on POST /session. Every
/// field is optional and empty means unknown. The SDK never probes the
/// hardware: pass only what your engine already exposes without a permission
/// prompt and without a hardware identifier. Each value is trimmed, kept to
/// printable characters and cut to 128 characters.
struct DeviceInfo {
    /// The device model name, such as "Pixel 7". Never a serial or unique id.
    std::string model;
    /// The OS version only, such as "14" or "10.0.22631", without the OS name.
    std::string os_version;
    /// The GPU renderer or adapter name.
    std::string gpu;
};

/// The ad formats the server reads.
inline constexpr std::array<std::string_view, 6> ad_formats{
    {"banner", "interstitial", "rewarded", "native", "app_open", "other"}};

/// The ad lifecycle steps the server reads.
inline constexpr std::array<std::string_view, 4> ad_results{
    {"shown", "clicked", "failed", "rewarded"}};

/// One ad lifecycle step (docs/sdk/ADS_ATTRIBUTION_CONTRACT.md). Build one by
/// hand or with a mediation adapter below, then pass it to Client::track_ad.
struct AdEvent {
    /// The network that served the ad: admob, applovin, ironsource, ...
    std::string network;
    /// One of ad_formats.
    std::string format;
    /// One of ad_results.
    std::string result;
    /// The game's own placement name. Empty is not sent.
    std::string placement;
    /// Revenue of this impression in micros of currency, as a digit string
    /// ("1500" is 0.0015). Empty is not sent. Only on a shown result.
    std::string revenue_micros;
    /// ISO 4217, three letters. Required with revenue_micros.
    std::string currency;
};

/// "0.0015" to "1500": decimal text in major units to whole micros, rounding
/// half up, on the digits (no float is ever multiplied). Empty when the text
/// is not a plain non-negative decimal.
std::string micros_from_decimal_string(const std::string& text);

/// A mediation callback's revenue double in major units to micros:
/// formatted to decimal text, then micros_from_decimal_string.
std::string micros_from_double(double major_units);

/// A mediation SDK's format label (BANNER, MREC, INTER, REWARDED,
/// rewarded_video, REWARDED_INTER, NATIVE, APP_OPEN, ...) to one of
/// ad_formats; anything unknown is "other".
std::string map_ad_format(const std::string& label);

// Mediation callback adapters. Each takes the values the mediation SDK's
// impression-level revenue callback reports, so this library never links
// that SDK, and returns a shown AdEvent with revenue. Send it with
// Client::track_ad. For clicks, rewards and load failures build an AdEvent
// with that result and no revenue.

/// AdMob paid event (AdValue): value_micros is already micros.
AdEvent ad_from_admob(long long value_micros, const std::string& currency_code,
                      const std::string& ad_source_name, const std::string& format,
                      const std::string& placement);
/// AppLovin MAX onAdRevenuePaid (MaxAd): revenue in USD major units.
AdEvent ad_from_applovin_max(double revenue, const std::string& network_name,
                             const std::string& format_label, const std::string& placement);
/// ironSource LevelPlay onImpressionDataSuccess (ImpressionData): revenue in
/// USD major units.
AdEvent ad_from_ironsource(double revenue, const std::string& ad_network,
                           const std::string& ad_unit, const std::string& placement);
/// TopOn onAdRevenue or a show callback's ATAdInfo: publisher revenue in
/// major units of currency.
AdEvent ad_from_topon(double publisher_revenue, const std::string& currency,
                      const std::string& network_name, const std::string& ad_type,
                      const std::string& placement);

/// Where this install was acquired. Sent once per install.
struct Attribution {
    /// utm, store_referrer, organic, or a partner name. Required.
    std::string source;
    std::string network;
    std::string campaign;
    std::string adset;
    std::string creative;
    /// When the player clicked or opened the link, epoch milliseconds. 0 is
    /// not sent.
    long long touch_time_ms = 0;
};

struct Config {
    /// Your publishable ingest key, gt_live_... or, for a build anyone can
    /// download, a public gt_pub_... key injected at build time. Empty makes
    /// the client inert: it writes no files, makes no request, starts no
    /// thread, and every call is a quiet no-op. status() is Status::no_key.
    std::string ingest_key;

    /// True silences the one warning an inert client (no key) logs.
    bool optional = false;

    /// Consent::opt_in sends nothing, and makes no device id, until the
    /// player's set_tracking_enabled(true). The default keeps the 0.2.0
    /// behaviour.
    Consent consent = Consent::opt_out;

    /// A short label of your own for this build, such as "native-release"
    /// or "itch-demo", sent on POST /session as distribution. At most 40
    /// characters (UTF-16 units, as the server counts), no control
    /// characters, surrounding whitespace trimmed; anything else is not sent
    /// and logs one warning. Empty sends nothing.
    std::string distribution;

    /// Base URL. Trailing slashes and a trailing "/api/v1" are accepted and
    /// normalized; empty means the default. Only change this if you self host.
    std::string api_url = "https://api.ravensight.io";

    /// Reported to the server as the client's game version.
    std::string game_version = "1.0.0";

    /// Reported platform. Empty uses the platform detected at compile time
    /// (windows, macos, linux, android, ios or unknown).
    std::string platform;

    /// Your own stable per install id. Empty (the default) uses a random
    /// "dev_" id saved in the storage directory.
    std::string device_id;

    /// Directory for the saved device id and the player's opt-out. Empty
    /// uses the per user default (see default_storage_dir). Set it on
    /// platforms with no HOME or APPDATA, such as Android or consoles.
    std::string storage_dir;

    /// Overrides the device id file path. Default: storage_dir/device_id.
    std::string device_id_file;

    /// Overrides the opt-out file path. Default: beside device_id_file when
    /// that is set (a file named ravensight_state), else storage_dir/state.
    std::string state_file;

    /// Offline queue cap. Oldest events are dropped first past this.
    int max_queue_size = limits::default_queue_cap;

    /// Keep unsent events in a file in the storage directory (queue file
    /// version 2), so events tracked offline or just before a crash or a
    /// kill are sent on the next launch, under the session, build and
    /// platform they were tracked in. On by default. The file is written
    /// within about a second of a change, atomically, and deleted when the
    /// queue is empty, the player opts out, or the device id is reset.
    /// Events older than 89 days are dropped when it is read. False keeps
    /// the queue in memory only. Never used during a playtest run.
    bool persist_queue = true;

    /// Optional device fields sent on POST /session. See DeviceInfo.
    DeviceInfo device;

    /// How often the worker attempts a flush. 0 or less flushes only on
    /// demand (explicit flush calls, 50 queued events, and shutdown).
    double flush_interval_seconds = 5.0;

    /// Per request timeout for the built in libcurl transport.
    double request_timeout_seconds = 15.0;

    /// Queues game_started when the client starts (or is first enabled) and
    /// game_exited during shutdown, once each.
    bool track_lifecycle_events = true;

    /// Start opted out by setting this false. Never saved: for the player's
    /// own choice, use set_tracking_enabled, which is remembered.
    bool enabled = true;

    /// A session token from another Ravensight client (usually the player's
    /// game client), sent once as joinToken when this client opens its
    /// session, so a dedicated server can share the player's session.
    std::string join_token;

    /// Playtest overrides. Normally left empty: the Ravensight Playtest
    /// runner sets RAVENSIGHT_PLAYTEST_TOKEN and RAVENSIGHT_PLAYTEST_RUN_ID
    /// (and RAVENSIGHT_PLAYTEST_JOB_ID, RAVENSIGHT_PLAYTEST_PERSONA), which
    /// the client reads when these are empty. See apply_playtest_args for
    /// the command line form.
    std::string playtest_token;
    std::string playtest_run_id;
    std::string playtest_job_id;
    std::string playtest_persona;

    /// Opt in to performance sampling. When true, Client::sample_frame
    /// samples the frame rate once a second and shutdown() sends one
    /// `health` event (median and slowest tenth frame rate, memory and boot
    /// time where the platform exposes them). Off by default.
    bool performance = false;

    /// Automatic error capture, on by default. Once the client has a key and
    /// the player's consent it installs a chained std::terminate handler
    /// (an uncaught exception or a std::terminate call is saved to a small
    /// file and sent on the next launch) and takes ravensight::log lines.
    /// Nothing is captured while the game's Errors switch on the server is
    /// off. Set false to opt the game out; Client::set_error_capture changes
    /// it during the run. track_error() is never affected.
    bool error_capture = true;

    /// Opt in, POSIX only: also record SIGSEGV, SIGBUS, SIGFPE, SIGILL and
    /// SIGABRT, with async-signal-safe writes only, chained to whatever
    /// handler was there before. Off by default. Needs error_capture.
    bool install_signal_handlers = false;

    /// Optional log sink for SDK activity. Called from the worker thread.
    /// Warnings (a refused key, the kill switch, a closed playtest) go to
    /// stderr when no sink is set.
    std::function<void(const std::string&)> log;

    /// Optional. Called on the worker thread whenever status() changes.
    std::function<void(Status)> on_status;

    /// Worker-thread notification after a config fetch: true for fresh/304,
    /// false for offline fallback. Never called for discarded identities.
    std::function<void(bool)> on_config_ready;
};

/// Aggregate counters, safe to read from any thread.
struct Stats {
    int queued = 0;
    int sent = 0;
    int dropped = 0;
    int batches = 0;
    int sessions = 0;
    /// The last error code seen, for example "invalid_join_token" or
    /// "offline". Empty when none.
    std::string last_error;
};

/// Result of a feedback submission, delivered to the callback.
/// Immutable prepared report; retain this handle for explicit retries and polling.
struct PreparedReport;
using ReportHandle = std::shared_ptr<PreparedReport>;
struct ReportResult {
    bool ok = false;
    std::string code, id, status, report_id;
    long http_status = 0;
};
using ReportCallback = std::function<void(const ReportResult&)>;

struct FeedbackResult {
    bool ok = false;
    /// Machine readable reason when ok is false. Local refusals, made
    /// without a request: empty_message, invalid_category, invalid_rating,
    /// shutting_down, or the current status code (disabled,
    /// tracking_disabled, playtest_job_closed, ...). Otherwise the server's
    /// error code, or no_session when no session could be opened.
    std::string code;
    /// HTTP status, 0 when the request never reached the server.
    long status = 0;
};

using FeedbackCallback = std::function<void(const FeedbackResult&)>;

/// Receives the suggestions array (empty on failure, while the client is not
/// sending, or when the game has no digest data yet). ok is false when no
/// request was made or the request failed.
using SuggestionsCallback = std::function<void(bool ok, const json::Value& suggestions)>;

/// A fresh random device id: "dev_" plus 32 hex characters from 16 bytes of
/// the operating system's random source.
std::string generate_device_id();

/// The per user directory where a Client keeps its device id and the
/// player's opt-out by default, or empty when the platform has none:
///   Windows: %APPDATA%\ravensight\<hash>
///   macOS and iOS: ~/Library/Application Support/ravensight/<hash>
///   elsewhere: $XDG_DATA_HOME (else ~/.local/share)/ravensight/<hash>
/// <hash> is the first 12 hex characters of SHA-256 of the ingest key.
std::string default_storage_dir(const std::string& ingest_key);

/// Saves the player's analytics choice for the client this config would
/// build, without a Client: call it from a settings screen before the
/// client exists. A saved opt-out wins over Config::enabled. Returns false
/// when the file could not be written, or during a playtest run (no-op).
bool set_tracking_enabled(const Config& config, bool enabled);

/// Copies --ravensight-playtest-token=... and --ravensight-playtest-run-id=...
/// from the command line into config, for any field that is still empty and
/// whose environment variable is unset (an explicit value, then the
/// environment, then the command line). Returns true when a token was taken.
bool apply_playtest_args(Config& config, int argc, const char* const* argv);

/// The sampling intervals, in seconds, a game's settings may give for
/// sampled positions. Anything else (absent, 0, 1, ...) is off.
inline constexpr std::array<int, 5> position_sample_seconds{{2, 5, 10, 30, 60}};

/// The most position samples one session sends.
inline constexpr int max_position_samples = 3600;

/// Where the player is, for Level heatmaps: x and y in the game's own units
/// (finite numbers) and the level's name (not empty).
struct Position {
    double x = 0.0;
    double y = 0.0;
    std::string level;
};

/// Returns the player's position, or std::nullopt when there is nothing to
/// sample (a menu, a cutscene). Called on the game's thread, from tick().
using PositionGetter = std::function<std::optional<Position>()>;

class Client {
public:
    /// Starts the worker thread using the built in libcurl transport. With
    /// an empty ingest key the client is inert instead: no thread, no
    /// transport, no files, one warning (unless Config::optional).
    explicit Client(Config config);

    /// Same, with a caller supplied transport. Used by the unit tests.
    Client(Config config, std::unique_ptr<Transport> transport);

    /// Calls shutdown().
    ~Client();

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // --- Tracking, thread safe and non blocking ----------------------------

    /// Queues an event. Never sends by itself: the worker sends on its timer,
    /// as soon as 50 events are queued, and on flush and shutdown. Returns
    /// false when the client is not sending (see status()) or shutting down,
    /// and when the event's data is over limits::max_event_bytes as JSON
    /// (dropped, counted in stats().dropped, last_error "event_too_large",
    /// one warning for the run). Every queued event's data carries an
    /// rs_event_id, so a resend can be recognised by the server.
    bool track(const std::string& event_name, const EventData& data = {});

    /// Asks the worker to flush now instead of waiting for the timer.
    /// Non blocking.
    void flush();

    /// Flushes and waits until the queue drains or timeout_seconds passes.
    /// Returns true when the queue is empty afterwards. Blocking: call it at
    /// a natural pause such as the end of a level, not from a callback.
    bool flush_and_wait(double timeout_seconds = 5.0);

    // --- Typed events ------------------------------------------------------
    //
    // Thin helpers over track(): each builds the reserved rs_* properties
    // and calls track(), so queueing, batching, retries and opt-out are
    // unchanged and the return value is track()'s. `extra` is merged first,
    // so a reserved key always wins over a caller key of the same name.
    // `event_name` overrides the default name when not empty. Nothing is
    // validated or thrown: a bad value is sent as given and the server
    // flags the event (it shows on the Implementation health card).

    /// A real money purchase. `amount` is whole minor units (499 is 4.99):
    /// an integer or a digit string. `currency` is upper-cased. `cart` and
    /// `transaction_id` are left out when empty. Default name: purchase.
    bool track_purchase(const Field& amount, const std::string& currency,
                        const std::string& item_type, const std::string& item_id,
                        const std::string& cart = "", const std::string& transaction_id = "",
                        const EventData& extra = {}, const std::string& event_name = "");

    /// In game currency or material moving. `flow` is "source" (gained) or
    /// "sink" (spent). `item_type` and `item_id` are left out when empty.
    /// Default name: resource_source or resource_sink.
    bool track_resource(const std::string& flow, const std::string& resource, double amount,
                        const std::string& item_type = "", const std::string& item_id = "",
                        const EventData& extra = {}, const std::string& event_name = "");

    /// A step through the game's structure. `status` is "start", "complete"
    /// or "fail". `p2` and `p3` are left out when empty. Default name:
    /// progression_start, progression_complete or progression_fail.
    bool track_progression(const std::string& status, const std::string& p1,
                           const std::string& p2 = "", const std::string& p3 = "",
                           std::optional<double> score = std::nullopt,
                           const EventData& extra = {}, const std::string& event_name = "");

    /// An error the game hit. `severity` is "debug", "info", "warning",
    /// "error" or "critical". The message is cut to 200 characters and the
    /// stack (left out when empty) to 2000. Default name: error.
    bool track_error(const std::string& severity, const std::string& message,
                     const std::string& stack = "", const EventData& extra = {},
                     const std::string& event_name = "");

    // --- Automatic error capture (Config::error_capture) -------------------

    /// Turns automatic capture on or off for this run. Never saved.
    void set_error_capture(bool enabled);

    /// True while this client holds automatic capture: a key, consent, the
    /// game's switch not known to be off, and no other Client holding it.
    bool is_error_capture_active() const;
    // --- Ads and attribution -------------------------------------------------

    /// One ad lifecycle step as an `rs_ad` event (the contract's fixed name).
    /// Refused locally, returning false with no event, when network, format
    /// or result is not usable, when revenue_micros is not a digit string, or
    /// when revenue comes without a three letter currency (or on a result
    /// other than shown).
    bool track_ad(const AdEvent& ad);

    /// track_ad with result "shown" and revenue.
    bool track_ad_revenue(const std::string& network, const std::string& format,
                          const std::string& placement, const std::string& revenue_micros,
                          const std::string& currency);

    /// Records where this install came from, once per install: the first
    /// call queues one `rs_attribution` event and saves a flag beside the
    /// device id, and later calls (in this run or any later one) return
    /// false and send nothing. The offline queue delivers it like any event.
    /// Empty fields are not sent. A device id reset forgets the flag.
    bool set_attribution(const Attribution& attribution);

    // --- Performance sampling (Config::performance) ------------------------

    /// Call once per rendered frame with the frame time in seconds. Takes at
    /// most one sample per second, keeps at most 600, and does nothing
    /// unless Config::performance is true. Cheap enough for the game loop
    /// and thread safe. shutdown() sends one `health` event from the
    /// samples, and nothing when none were taken.
    void sample_frame(double dt_seconds);

    /// Copies an encoded PNG/JPEG/WebP (<=1 MB). Empty image sends text only.
    /// Supply a stable 8–80 character client ID. No network or billing at preparation.
    /// Invalid input returns null. Callbacks run on the worker, or caller for local refusal.
    ReportHandle prepare_report(const std::string& client_id, const std::string& message,
                                const std::string& category = "other", const std::string& image = "");
    /// Explicit submit/retry, status and cancel. Never silently falls back to text.
    void submit_report(ReportHandle report, ReportCallback callback);
    void report_status(ReportHandle report, ReportCallback callback);
    void cancel_report(ReportHandle report, ReportCallback callback);

    // --- Sampled positions (Level heatmaps) --------------------------------
    //
    // Off by default. The studio turns it on in the game's settings; the
    // settings and session answers then give positionSampling.intervalSeconds
    // (2, 5, 10, 30 or 60; anything else is off). The client has no timer
    // of its own for this: the game calls tick() from its own loop, and the
    // getter runs inside tick(), on the game's thread, never on the worker.

    /// Sets (or replaces) the getter. Every interval the server gives,
    /// tick() calls it and sends one `rs_position` event with data
    /// { rs_kind: "position", rs_x, rs_y, level } through track(), so
    /// consent, the queue, the event id and batching apply. At most
    /// max_position_samples a session, none while the client is not
    /// collecting or set_backgrounded(true) holds. A getter that throws or
    /// returns a bad position sends nothing and logs one warning for the
    /// run. Returns false for an empty getter, on an inert client with no
    /// key, and after shutdown().
    bool sample_positions(PositionGetter getter);

    /// Stops sampling positions and drops the getter. Safe at any time.
    void stop_sampling_positions();

    /// Call once per frame (or at least once a second) from the game's own
    /// thread with the seconds since the last call. Drives position
    /// sampling: when the server's interval has passed it calls the getter
    /// on this thread. Cheap when sampling is off. Never throws.
    void tick(double dt_seconds);

    /// Tell the client the game is in the background, minimised or paused
    /// by the platform (true), or back in front (false). No positions are
    /// sampled while it is true. Not saved.
    void set_backgrounded(bool backgrounded);

    /// The interval the last settings or session answer gave, in seconds;
    /// 0 is off.
    int position_sample_interval() const;

    /// True while a getter is set and the server's interval is on.
    bool is_sampling_positions() const;

    // --- Feedback and suggestions ------------------------------------------

    /// Submits free form player feedback. category is optional (empty) or one
    /// of feedback_categories; rating is 0 to omit it, or 1 to 5. A local
    /// refusal (see FeedbackResult::code) calls back at once on the calling
    /// thread with no request; otherwise the callback runs on the worker.
    void submit_feedback(std::string message, std::string category = "", int rating = 0,
                         FeedbackCallback callback = nullptr);

    /// EXPERIMENTAL. Fetches AI generated design suggestions for this game.
    /// Empty until the game has enough data for a weekly digest, and the
    /// shape of each entry may change, so do not build game logic on it.
    /// While the client is not sending (or the key was refused) it calls back
    /// at once with (false, empty array) and makes no request; otherwise the callback
    /// runs on the worker thread.
    void fetch_suggestions(SuggestionsCallback callback);

    /// Refresh public game configuration asynchronously; requires consent.
    ///
    /// Experiment exposure: the first typed read below in a run (any key)
    /// marks every experiment the last fetch assigned as exposed. From then
    /// on each event queued carries rs_exp_<key> = <variant>, and one
    /// rs_exposure event is queued at that moment. Events queued before the
    /// first read carry no tag. An experiment missing from a later fetch is
    /// no longer tagged. A well-formed rs_exp_ value the game sets itself is
    /// left as it is.
    void fetch_config();
    bool get_config_bool(const std::string& key, bool fallback) const;
    double get_config_number(const std::string& key, double fallback) const;
    std::string get_config_string(const std::string& key, const std::string& fallback) const;
    /// Returns only object/array values; all other types use fallback.
    json::Value get_config_json(const std::string& key, const json::Value& fallback) const;

    // --- Opt-out and identity ----------------------------------------------

    /// Runtime on and off, not saved (the game's own switch). Disabling
    /// discards anything still queued. Enabling a client that started
    /// disabled runs the settings check and queues game_started then.
    void set_enabled(bool enabled);
    /// The game's own switch (Config::enabled, set_enabled). Always false
    /// for an inert client with no key.
    bool is_enabled() const;

    /// True only while the client is collecting: it has a key, and nobody
    /// switched it off (the game, the player, Consent::opt_in without a
    /// yes, the server, or a refused key). Use it to skip work that only
    /// feeds analytics.
    bool is_collecting() const;

    /// The player's choice, saved to state_file at once and read by every
    /// later Client. Turning it off discards the queue and stops sending.
    /// With Consent::opt_in, true is the yes that starts everything (the
    /// first moment a device id exists), and events tracked right after it
    /// are queued while the settings check runs; false again keeps the
    /// device id (reset_device_id forgets it). The choice is saved while
    /// inert or after a refused key too, but nothing restarts this run.
    /// A no-op that logs one line during a playtest run.
    void set_tracking_enabled(bool enabled);

    /// False when the player has opted out with set_tracking_enabled(false),
    /// or with Consent::opt_in has not said yes.
    bool is_tracking_enabled_by_player() const;

    /// Mints and saves a new random device id, discards the queue and drops
    /// the session, so nothing links the old id to the new one. While the
    /// client is disabled or opted out the old saved id is deleted and the
    /// new one is saved once the client may send again. Returns the
    /// new id. With Consent::opt_in and no yes, the saved id is deleted and
    /// none is made: it returns an empty string. A no-op that logs one line
    /// during a playtest run (it returns the current id), and a no-op on an
    /// inert client.
    std::string reset_device_id();

    // --- Identify players who sign in --------------------------------------

    /// Links this device to the game's own account id, so one person on
    /// two devices, or before and after sign-in, counts as one player. The
    /// id is checked here and used exactly as given: it must not be empty,
    /// at most 256 bytes of UTF-8, and contain no '@' (emails and handles
    /// are refused). A refusal returns false, logs one line, and changes
    /// nothing. The raw id never leaves the device and is never written to
    /// disk: once the session answer gives the game's salt, the client
    /// keeps only the salted hash (beside the device id) and sends it once
    /// per session with the session token. Before that, and before consent
    /// with Consent::opt_in, the id waits in memory. Signing in as another
    /// account calls reset_identity() first. Never blocks; the request runs
    /// on the worker after any queued events.
    bool identify(const std::string& account_id);

    /// For sign-out: forgets the stored identity (and an id still waiting)
    /// and switches to a fresh device id exactly as reset_device_id() does,
    /// so the next player's events are not linked to this account. Sends
    /// nothing. With nothing stored or waiting it does nothing.
    void reset_identity();

    /// True while an identity is stored, or an accepted id waits for the
    /// session answer. The account id itself can never be read back.
    bool is_identified() const;

    // --- Campaign links ----------------------------------------------------

    /// The Ravensight campaign link this player arrived by: the `rs_link`
    /// value (24 hex characters) your deep link, universal link, App Link
    /// or install referrer handler pulled out of the incoming address. It
    /// goes once, as `campaignLink`, with the next session this client
    /// opens for its player, and is forgotten when the server accepts that
    /// session; a failed attempt keeps it for the next. Returns true when
    /// `link_id` is a link id and is now waiting; anything else returns
    /// false and leaves a waiting link as it was. A later valid call
    /// replaces it. Best called before the first session. Never sent in a
    /// playtest run or with a join token, before consent, or without a
    /// key, and never written to disk. The web is not a supported target;
    /// a build compiled with Emscripten anyway reads `rs_link` from the
    /// page's address once, when the first client is constructed.
    bool set_campaign_link(const std::string& link_id);

    // --- State -------------------------------------------------------------

    /// Why the client is or is not sending. Changes are also reported to
    /// Config::on_status on the worker thread.
    Status status() const;

    /// False once sending stopped for the rest of the run: the server kill
    /// switch (GET /settings or a 403 tracking_disabled), a refused key, or
    /// a closed or invalid playtest. status() says which.
    bool tracking_enabled() const;

    /// True once a valid session token is held.
    bool is_ready() const;

    /// The current session token, empty until a session opens. Hand it to
    /// a game server, which passes it as Config::join_token.
    std::string session_token() const;

    /// True when this run is a Ravensight Playtest run (a token was found).
    bool is_playtest() const;

    /// The device id in use. "pt-<run id>" during a playtest run. Empty on
    /// an inert client with none saved, and with Consent::opt_in before the
    /// first yes.
    std::string device_id() const;
    const std::string& api_url() const { return api_url_; }

    Stats stats() const;

    /// Queues the one `health` summary (Config::performance, only if a
    /// sample was taken), game_exited (when lifecycle events are on), makes one final
    /// flush attempt and joins the worker. Blocking for at most about 1.5
    /// seconds past any request already in flight with the built in
    /// transport. Idempotent; the destructor calls it too.
    void shutdown();

    /// Trims whitespace, strips trailing slashes and a trailing /api/v1,
    /// then appends /api/v1. Empty gives https://api.ravensight.io/api/v1.
    static std::string normalize_api_url(const std::string& url);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
    std::string api_url_;
};

} // namespace ravensight
