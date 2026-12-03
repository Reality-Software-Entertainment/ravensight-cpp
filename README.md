# Ravensight for C++

Official C++ SDK for [Ravensight](https://ravensight.io) player analytics.

Sessions, batched events, an offline queue, rate limit handling and a server
side kill switch, in one small C++17 library. The only dependency is libcurl
for transport; JSON is handled by the SDK's own tiny writer and reader.

## Remote configuration and experiments (0.3.1)

Every successful session start fetches public game configuration through the existing ingest key. You can also call `client.fetch_config()` to refresh. The fetch uses the current device, platform and game version; game and environment come from the key.

```cpp
std::atomic<bool> config_finished{false};
ravensight::Config options;
options.ingest_key = "YOUR_PUBLISHABLE_INGEST_KEY";
options.on_config_ready = [&](bool fresh) {
    // Worker thread: signal your game loop, do not call shutdown here.
    config_finished.store(true);
};
ravensight::Client client(options);
// Safe before readiness, offline, or when a value has the wrong type:
double speed = client.get_config_number("enemy_speed", 2.0);
bool enabled = client.get_config_bool("show_hint", true);
auto label = client.get_config_string("welcome_text", "Welcome");
auto layout = client.get_config_json("layout", ravensight::json::Value::parse("{}"));
```

The callback receives `true` for an accepted fresh response or HTTP 304, and `false` for a failed refresh retaining any cached values. Getters never coerce types. The JSON getter accepts objects and arrays; absent/scalar values use the fallback. A scoped disk cache under the SDK storage directory is available offline, and its exact ETag is reused. Changing endpoint, ingest key, device ID, platform or build cannot reuse another scope's values. Playtests use memory only. No config cache is read and no config request is made before consent. Opt-out, disabling and identity reset clear active values and invalidate pending responses.

**Exposure.** A fetch alone is not an exposure. The first typed read in a run (`get_config_bool`, `get_config_number`, `get_config_string` or `get_config_json`, any key) marks every experiment the last fetch assigned as exposed: one `rs_exposure` event is queued at that moment, and every event queued after it carries `rs_exp_<experiment_key>` = `<variant>`. Events queued before the first read carry no tag, and an event stored offline keeps the tag it was queued with. An experiment missing from a later fetch (stopped) is no longer tagged from the next event on. A well-formed `rs_exp_` value your game sets itself is kept; a malformed one is removed. A run is one launch of the client; `reset_device_id()` starts a new one. Do not log or display the device id beside config values: anyone holding the build's key and a device id can fetch that device's config. Documents are limited to 50 keys, 8 KB per value, JSON depth 20 and 10 experiment assignments; malformed documents retain the last valid snapshot. Configuration is public game data, never a place for credentials or secrets. A fresh fetch costs one ordinary event; a conditional 304 costs none.

* API base: `https://api.ravensight.io/api/v1`
* Docs: https://ravensight.io/docs/
* Privacy: a random per-install device id, no advertising identifier, a saved player opt-out (`client.set_tracking_enabled(false)`) and a reset (`client.reset_device_id()`), no tracking permission prompt needed. What your store label can say: https://ravensight.io/docs/#privacy-label
* C++17, CMake 3.16 or newer, libcurl
* Shipping a build anyone can download? Read [Public builds](#public-builds).

## Verification status

Version 0.3.0 was built and its unit tests run on macOS 27.0.1 with Apple
clang 21.0.0, CMake 4.3.4 and libcurl 8.7.1, using the commands in
[Running the tests](#running-the-tests): the combined public-build and typed-event suite, with no
network involved. The CI workflow builds and runs the same suite on Linux
with gcc and clang on pushes to main and on pull requests; it has not run
on 0.3.0 yet. Windows (including the `BCryptGenRandom` and `%APPDATA%`
paths), Android, iOS and consoles have not been built or run, and the SDK
has **not** yet shipped inside a released game.

Read the code before you ship it in a release build, and please open an
issue with anything you hit.

## Install

### CMake FetchContent

```cmake
include(FetchContent)
FetchContent_Declare(ravensight
    GIT_REPOSITORY https://github.com/Reality-Software-Entertainment/ravensight-cpp.git
    GIT_TAG v0.8.0)
FetchContent_MakeAvailable(ravensight)

target_link_libraries(your_game PRIVATE ravensight::ravensight)
```

### As a subdirectory

```bash
git clone https://github.com/Reality-Software-Entertainment/ravensight-cpp.git third_party/ravensight
```

```cmake
add_subdirectory(third_party/ravensight)
target_link_libraries(your_game PRIVATE ravensight::ravensight)
```

### System install

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build
```

Then `find_package(ravensight REQUIRED)` and link `ravensight::ravensight`.

The library builds static by default; pass `-DBUILD_SHARED_LIBS=ON` for a
shared library. libcurl must be findable via `find_package(CURL)`; on Debian
or Ubuntu that is `apt install libcurl4-openssl-dev`, on macOS it ships with
the system.

## Quickstart

```cpp
#include <ravensight/ravensight.hpp>

ravensight::Config config;
config.ingest_key = "gt_live_your_key";       // from the Ravensight dashboard
config.game_version = "1.0.0";

ravensight::Client client(config);            // starts the worker thread

client.track("level_completed", {
    {"level", 3},
    {"deaths", 2},
    {"seconds", 41.7},
});
```

That is the whole setup. The client reads the server kill switch, opens a
session and sends queued events from its own background thread. The device
id is saved in a per user directory (see [Device id and storage](#device-id-and-storage)),
so the same install counts as the same player across launches. Destroying
the client (or calling `shutdown()`) sends `game_exited` and a final best
effort flush.

## API

Everything game code needs is on `ravensight::Client`:

| Call | What it does |
| --- | --- |
| `client.track(name, data)` | Queues an event. `data` is optional. Returns false when the client is not sending, or when the event's data is over 8,192 bytes as JSON (dropped). Non blocking. |
| `client.track_purchase(amount, currency, item_type, item_id, ...)` | Typed purchase event. See [Typed events](#typed-events). |
| `client.track_resource(flow, resource, amount, ...)` | Typed resource source or sink event. |
| `client.track_progression(status, p1, p2, p3, score, ...)` | Typed progression start, complete or fail event. |
| `client.track_error(severity, message, stack, ...)` | Typed error event, message and stack cut to the limits. |
| `client.set_error_capture(bool)` | Turns automatic error capture on or off for this run. Not saved. See [Error capture](#error-capture). |
| `client.is_error_capture_active()` | True while this client holds automatic error capture. |
| `client.sample_frame(dt_seconds)` | Call once per frame. With `Config::performance` it samples the frame rate once a second. |
| `client.sample_positions(getter)` | Samples where the player is when the studio turns it on. See [Sampled positions](#sampled-positions). |
| `client.stop_sampling_positions()` | Stops sampling positions. |
| `client.tick(dt_seconds)` | Call once per frame from your game's thread. Runs the position getter when the interval has passed. |
| `client.set_backgrounded(bool)` | Tells the client the game is in the background: no position samples meanwhile. |
| `client.flush()` | Asks the worker to flush now. Non blocking. |
| `client.flush_and_wait(timeout)` | Flushes and waits for the queue to drain. Blocking. |
| `client.submit_feedback(message, category, rating, callback)` | Posts player feedback. The callback gets a `FeedbackResult`. |
| `client.fetch_suggestions(callback)` | EXPERIMENTAL. AI generated design suggestions for your game. |
| `client.set_tracking_enabled(bool)` | The player's analytics choice, saved and remembered across launches. |
| `client.reset_device_id()` | A fresh random identity from now on. Returns the new id. |
| `client.set_campaign_link(id)` | The campaign link id your deep link handler received, sent once with the next session. See [Campaign links](#campaign-links). |
| `client.set_enabled(bool)` | Runtime on and off for your own logic. Not saved. |
| `client.is_collecting()` | True only while the client is collecting: a key, enabled, the player's choice allows it, the kill switch on and the key accepted. |
| `client.status()` | Why the client is or is not sending (see [Status and reasons](#status-and-reasons)). |
| `client.session_token()` | The current session token, empty until a session opens. |
| `client.device_id()` | The id in use. |
| `client.is_ready()` | True once a session exists. |
| `client.tracking_enabled()` | False once sending stopped for the run (kill switch, a refused key or a closed playtest). |
| `client.is_playtest()` | True during a Ravensight Playtest run. |
| `client.stats()` | Queued, sent, dropped, batch and session counters, and the last error code. |
| `client.shutdown()` | `game_exited`, a final flush and worker join. The destructor calls it too. |

Free functions: `ravensight::log(level, message)` and `ravensight::log_sink()`
feed your game's log to error capture, `ravensight::parse_log_level(name, level)`
reads a level name, `ravensight::set_tracking_enabled(config, bool)` saves the
player's choice before a client exists, `ravensight::apply_playtest_args(config, argc, argv)`
reads the playtest command line flags, `ravensight::default_storage_dir(key)`
returns the default storage path, and `ravensight::feedback_categories` lists
the six feedback categories.

Event payloads are flat key/value pairs. Values can be strings, integers,
floating point numbers, bools or nullptr, written as a brace initializer
list at the call site. They are serialized by the SDK's own JSON writer, so
there is no third party JSON dependency to vendor.

### Feedback

```cpp
client.submit_feedback("The boss fight drags", "suggestion", 3,
    [](const ravensight::FeedbackResult& result) {
        if (!result.ok) {
            printf("feedback rejected: %s\n", result.code.c_str());
        }
    });
```

The category is optional (pass `""`) or one of `bug`, `suggestion`,
`complaint`, `praise`, `playtest`, `other` (`ravensight::feedback_categories`).
The rating is `0` to leave it out, or `1` to `5`. Anything else is refused
on the spot with `invalid_category` or `invalid_rating` and no request is
made; so is an empty message (`empty_message`) and any feedback while the
client is not sending (the code is the current reason, for example
`disabled`).

## Levels and deaths

The dashboard's level funnel, per level deaths and journeys read your event
names: names containing `died`, `destroyed` or `killed` count as deaths,
`start`, `begin` or `enter` as level starts, and `complet`, `finish`, `win`
or `clear` as completions. To say it explicitly, set `rs_kind` in the event
data to `level_start`, `level_complete`, `death`, or `none` to opt an event
out. It is read before the name, and an unknown value falls back to the
name. Keys that start with `rs_` are reserved for Ravensight.

```cpp
client.track("boss_phase_begin", {{"level", "castle"}, {"rs_kind", "none"}});
client.track("run_over", {{"level", "castle"}, {"rs_kind", "death"}});
```

## Typed events

The Implementation health card, the economy, progression and health pages
read events that carry a few reserved `rs_` properties. These helpers build
them for you and call `track()`, so queueing, batching, retries and opt-out
behave as before, and each returns what `track()` returns. They never throw:
a value the server cannot read is sent as given and the event is flagged on
the Implementation health card instead.

Every helper takes an optional `extra` property list, merged first so a
reserved key always wins over a key of yours, and an optional event name
that replaces the default.

```cpp
// Money is whole minor units: 499 is 4.99. An integer or a digit string.
// The currency is upper-cased. Default event name: purchase.
client.track_purchase(499, "usd", "pack", "gems_500", "cart_1", "txn_9");

// flow is "source" or "sink". Default name: resource_source or resource_sink.
client.track_resource("sink", "gold", 120.0, "weapon", "iron_sword");

// status is "start", "complete" or "fail"; p2, p3 and score are optional.
// Default name: progression_start, progression_complete or progression_fail.
client.track_progression("complete", "world1", "level3", "", 1250.5);

// severity is debug, info, warning, error or critical. The message is cut to
// 200 characters and the stack to 2000. Default name: error.
client.track_error("error", "save file unreadable", "at load_save()");

// Extra properties and a custom event name.
client.track_purchase(99, "usd", "skin", "red_cape", "", "",
                      {{"source", "shop"}}, "iap");
```

## Error capture

Errors in a live game go unnoticed unless something reports them. The SDK
reports them as ordinary `error` events: one captured error is one event on
the shared event meter, and spend is bounded on the device by the caps
below.

### What is automatic and what needs one line

C++ has no engine for the SDK to hook, so "on by default" means this:

| What | How it starts | What is sent |
| --- | --- | --- |
| An uncaught exception, or any `std::terminate` call | **Automatic.** A `Client` with `Config::error_capture` (default `true`) installs a `std::terminate` handler once it has a key and consent. | On the **next launch**: `rs_source: "crash"`, `rs_severity: "critical"`, `rs_error_type` (the exception's type, for example `std::runtime_error`) and `rs_message` (its `what()`). |
| Your game's log | **One host line.** Route your logger to `ravensight::log(level, message)`, or hand it `ravensight::log_sink()`. | Every line feeds the trail; a line at `LogLevel::error` is sent as `rs_source: "log"`, `rs_severity: "error"`, and a line at `critical` as `rs_severity: "critical"`. |
| Fatal signals (`SIGSEGV`, `SIGBUS`, `SIGFPE`, `SIGILL`, `SIGABRT`) | **Opt in**, POSIX only: `Config::install_signal_handlers = true`. Off by default. | On the next launch: `rs_source: "crash"`, `rs_severity: "critical"`, `rs_error_type: "SIGSEGV"`. |
| `client.track_error(...)` | Your call, as before. | As you wrote it, never blocked by the switches below. |

```cpp
ravensight::Config config;
config.ingest_key = RAVENSIGHT_KEY;
ravensight::Client client(config);   // the terminate handler is now installed

// The one host line: wherever your game logs.
void my_log(MyLevel level, const std::string& text) {
    ravensight::LogLevel rs = ravensight::LogLevel::info;
    ravensight::parse_log_level(my_level_name(level), rs);  // "warn", "error", "fatal", ...
    ravensight::log(rs, text);
}
```

`ravensight::log` is thread safe, never blocks on the network and never
throws. It reaches the first `Client` built with a key; a second `Client` in
the same process (a dedicated server with one client per player, say) does
not capture, and `is_error_capture_active()` says which one does.

### How a crash is sent

The terminate handler records the active exception's type and `what()` (or
`std::terminate called without an active exception`), scrubs it, writes one
small file synchronously (`crash` in the storage directory, readable by the
player's account only), then calls the handler that was installed before it,
or `std::abort` when there was none. The game dies
exactly as it would have. The next launch with a key and consent reads the
file, deletes it, scrubs the text and sends one event. A crash is sent at most
once, and one older than 30 days, or saved before `reset_device_id()`, is
deleted unsent. There is no stack: C++17 has no portable stack trace, so pass one
through `track_error` if your game has its own.

The signal handlers let a handler that was there before run first: a
scripting runtime or a guard page that handles a signal as part of normal
running is never reported as a crash. Only a signal that falls through to
the default action is recorded, with `open`, `write` and `close` (all
async-signal-safe), before the default runs and the process dies as it would
have. They are installed with `SA_ONSTACK`, and the installing thread gets an
alternate signal stack when it has none, so a stack overflow on that thread
can still be recorded (other threads need their own `sigaltstack`). After an
uncaught exception, the `SIGABRT` that `std::abort` raises does not write a
second record.

**Windows.** With the Microsoft runtime `std::set_terminate` applies to one
thread, not the process. The SDK installs the handler on the thread that
builds the `Client` (or later turns capture on) and on its own worker
thread, once each. An uncaught exception on any other thread of yours is
not recorded unless that thread calls `std::set_terminate` itself. The
Windows path has not been built or run yet. Playtest runs
keep nothing on disk, so they do not record crashes; the log sink still works.

### The gate

Nothing is installed and nothing is sent:

* without a key (an inert client),
* before consent (`Consent::opt_in` before the yes, or after an opt-out;
  saying no also deletes any saved crash),
* while the game's **Errors** switch on the server is off
  (`errorCapture.enabled` on the settings and session answers; an answer
  without it means on),
* with `Config::error_capture = false` or `client.set_error_capture(false)`.

**Boot errors.** With a key and consent, capture starts before the server's
first answer. Up to 5 captures are held in memory until it arrives: sent when
it says capture is on, discarded unsent otherwise. A saved crash goes through
the same hold.

### Caps, scrubbing and the trail

* **Caps per run**, dropped silently on the device: 30 captures, 3 per local
  key (type, message with numbers, ids and quoted text templated away, and
  the first stack line), a token bucket of 6 a minute, and 10 trails. A
  `Client` run is one session unless it expires; a new device id
  (`reset_device_id`) starts the caps again.
* **Scrubbed on the device** before queueing, with the server's rules:
  emails become `[email]`; `Bearer` tokens, JWT-shaped strings, `gt_` keys
  and runs of 32 or more of `A-Z a-z 0-9 + / = _ -` become `[token]`,
  with or without a digit, unless the run is a code name in a call or
  member place (`menu.on_pointer_click_handler`, `f_name(`) or a path that
  starts with `/` or ends in a real file extension, every piece made of
  plain words under 32 characters; IPv4 and IPv6 become `[ip]`, IPv6 short
  forms included (`::1`, `fe80::1`, `::ffff:1.2.3.4`); `/Users/<name>`,
  `/home/<name>`, `C:\Users\<name>` and `C:\Documents and Settings\<name>`
  become `~`, the whole name, spaces included; a URL loses its query,
  fragment and `user:password@`, even when it is joined to the word before
  it (scrub contract version 8). Every rule runs in linear time. Text is cut to 4 times the field's limit
  before scrubbing, then to the limit: message 200 characters, type 100.
* **The trail** is an in-memory ring of the last 20 lines (log lines at any
  level, and the names of events you track), `+<ms since start> <level> <text>`,
  each scrubbed and cut to 120 characters, at most 1,500 in all. It is sent
  only with an error, only when the game's trail switch
  (`errorCapture.trail`, off by default) is on, and never written to disk.
* **Never sent:** request bodies, headers, query strings, the SDK's own log
  lines (anything starting with `Ravensight`, and anything your
  `Config::log` sink hands back to `ravensight::log`), and `rs_fp` (the
  server computes the fingerprint).
* **Queue order.** Gameplay events always stay ahead of captured errors in
  the queue, and at the queue cap a captured error is dropped first, so an
  error storm never costs a gameplay event.

### Health sampling

Performance sampling is opt in. Set `Config::performance = true` and call
`client.sample_frame(dt)` once per rendered frame with the frame time in
seconds. The client has its own worker thread and no frame hook, so your game
loop makes the call. It takes at most one sample per second and keeps at most
600. When the client shuts down it sends exactly one `health` event with the
median and the slowest tenth (10th percentile, nearest rank) frames per second,
plus memory in megabytes and boot time in milliseconds (process start to
client construction) on macOS and Linux. Windows, Android and consoles send
frame rates only. If no sample was taken, nothing is sent.

```cpp
ravensight::Config config;
config.ingest_key = "gt_live_...";
config.performance = true;
ravensight::Client client(config);

while (running) {
    const double dt = render_frame();
    client.sample_frame(dt);
}
client.shutdown(); // sends the one health event, then game_exited
```

The session request also carries `"sdk": "cpp/<version>"`.

## Sampled positions

Level heatmaps can show where players spend their time. Sampling is off by
default: the studio turns it on in the game's settings, and the client reads
the interval (every 2, 5, 10, 30 or 60 seconds) from the server. Until then
nothing is sampled and your getter is never called.

Give the client a getter and call `tick(dt)` from your game loop. The client
has no timer of its own for this, so the getter always runs inside `tick()`,
on your game's thread, never on the worker. Return the player's position in
your own units and the level's name, or `std::nullopt` in a menu or a cutscene.

```cpp
client.sample_positions([&]() -> std::optional<ravensight::Position> {
    if (!world.in_level()) return std::nullopt;
    return ravensight::Position{player.x, player.y, world.level_name()};
});

while (running) {
    const double dt = update_and_render();
    client.tick(dt);
}

// When the game is minimised or sent to the background:
client.set_backgrounded(true);
```

* Each sample is one `rs_position` event with `rs_kind: "position"`,
  `rs_x`, `rs_y` and `level`, sent through `track()`, so consent, the
  queue and batching apply.
* Each sample is one event on the event meter. At every 5 seconds an hour of
  play is 720 events. Turning the setting off stops the samples, and the
  charge, for builds already shipped.
* At most one sample per interval (a long frame does not catch up) and at
  most 3,600 a session. Nothing is sampled without a key, before the
  player's consent, while the client is not collecting, or while
  `set_backgrounded(true)` holds.
* A getter that throws, or returns a position without finite `x` and `y`
  and a level name, sends nothing and logs one warning for the run.
* `stop_sampling_positions()` stops it; `shutdown()` stops it for good.
  `position_sample_interval()` and `is_sampling_positions()` say what the
  server gave and whether sampling is on.

## Configuration

| Field | Default | Meaning |
| --- | --- | --- |
| `ingest_key` | empty | Your publishable `gt_live_...` key, or a public `gt_pub_...` key. Empty makes the client inert (see [Public builds](#public-builds)). |
| `optional` | off | Silences the one warning an inert client logs. |
| `consent` | `Consent::opt_out` | `Consent::opt_in` sends nothing, and makes no device id, until `set_tracking_enabled(true)`. |
| `distribution` | empty | A short label for this build, sent on the session. At most 40 characters, no control characters, otherwise not sent. |
| `api_url` | `https://api.ravensight.io` | Only change this if you self host. Trailing slashes and a trailing `/api/v1` are accepted; `/api/v1` is always appended. |
| `game_version` | `1.0.0` | Reported to the server. |
| `platform` | detected | windows, macos, linux, android, ios or unknown, from compile time detection. |
| `device_id` | empty | Your own stable per install id. Empty uses a random saved `dev_` id. |
| `storage_dir` | per user default | Where the device id and the player's opt-out are saved. |
| `device_id_file` | `storage_dir/device_id` | Overrides the device id file. |
| `state_file` | `storage_dir/state` | Overrides the opt-out file. Beside `device_id_file` (named `ravensight_state`) when only that is set. |
| `max_queue_size` | `500` | Offline queue cap. Oldest events are dropped first. |
| `flush_interval_seconds` | `5` | Worker flush timer. `0` or less sends only on demand, at 50 queued events and at shutdown. |
| `request_timeout_seconds` | `15` | Per request timeout. |
| `track_lifecycle_events` | on | Sends `game_started` and `game_exited`, once each. |
| `enabled` | on | Start with the client off. Never saved. |
| `join_token` | empty | A session token from the player's client, sent once as `joinToken` (see [Dedicated servers](#dedicated-servers)). |
| `playtest_token`, `playtest_run_id`, `playtest_job_id`, `playtest_persona` | empty | Playtest overrides. Normally read from the environment (see [Playtest](#playtest)). |
| `error_capture` | on | Automatic error capture: the terminate handler and `ravensight::log`. See [Error capture](#error-capture). |
| `install_signal_handlers` | off | POSIX only: also record fatal signals for the next launch. |
| `persist_queue` | on | Keep unsent events in a file in the storage directory, so they are sent on the next launch (see [How delivery works](#how-delivery-works)). |
| `device` | empty | Optional `model`, `os_version` and `gpu`, sent once on the session (see [Device id and storage](#device-id-and-storage)). |
| `log` | none | Optional log sink, called from the worker thread. Without one, warnings go to stderr. |
| `on_status` | none | Optional, called on the worker thread when `status()` changes. |

## Automatic events

Two lifecycle events are sent without a `track` call, unless
`track_lifecycle_events` is off (captured errors are described in
[Error capture](#error-capture)):

* `game_started`, queued once when the client is constructed, so it is the
  first event and carries the real start time. A client constructed
  disabled or opted out queues it when it is first enabled instead, still
  once per run. If the server's kill switch is on, it is discarded unsent.
* `game_exited`, queued once in `shutdown()` (and so in the destructor),
  followed by one best effort flush that holds the quit for at most about
  1.5 seconds with the built in transport.

Pause and resume are not sent. The C++ SDK has no engine or operating
system lifecycle hooks, so it does not see a mobile app going to the
background: on iOS or Android, call `client.flush()` from your own
background handler. The background session rules the mobile SDKs follow
are not implemented here.

## Status and reasons

`client.status()` returns a `ravensight::Status`, and `ravensight::to_string`
turns it into the reason code shared by every Ravensight SDK. Set
`config.on_status` to be told when it changes (on the worker thread).

| Status | Code | Meaning |
| --- | --- | --- |
| `ok` | empty | Sending, or about to. |
| `no_key` | `no_key` | Built with an empty `ingest_key`. Inert for the client's lifetime. |
| `disabled` | `disabled` | `enabled` is false, `set_enabled(false)`, the player opted out, or `Consent::opt_in` and no yes yet. Nothing touches the network. |
| `invalid_key` | `invalid_key` | The key was refused (`401`, or a `403` other than the codes below) by the settings check, the session, a batch, feedback or suggestions. Logged once as `Ravensight: ingest key refused (invalid_key), sending stopped for this run. Check your gt_live_ key.` The run ends: the queue is cleared and nothing is retried, not even by `flush()`. A `401` on a batch is an expired session instead: the client opens a new one first. |
| `tracking_disabled` | `tracking_disabled` | The server kill switch, from `GET /settings` or a `403 tracking_disabled`. The queue is cleared and nothing more is sent this run. |
| `offline` | `offline` | No connection, a timeout or a server error. Retried from 10 seconds, doubling to 5 minutes, each wait spread by plus or minus 20 percent. |
| `rate_limited` | `rate_limited` | `429`, or `503` with `Retry-After`. The SDK waits exactly `Retry-After` seconds. |
| `session_failed` | `session_failed` | The session could not be opened, or a playtest token was invalid or came without a run id (those two stop the run). |
| `playtest_job_closed` | `playtest_job_closed` | The playtest job finished. Nothing more is sent this run. |

## Public builds

For a game anyone can download, fork or build from source: a demo, a jam
entry, an open source project. Nothing here changes a game that sets a key
and none of these options.

* **No key, no analytics.** A `Client` built with an empty `ingest_key` no
  longer throws. It is inert: no worker thread, no transport (libcurl is
  never touched), no file written, no request, and every call is a quiet
  no-op. `status()` is `Status::no_key`, `is_enabled()` and
  `is_collecting()` are false, and one warning is logged
  (`config.optional = true` silences it). So a public repository can ship
  with no key in it, and a clone or a development build sends nothing.
* **Inject the key at build time, never commit it.** Use a public `gt_pub_`
  key for builds anyone can download, passed in by your release build, for
  example as a compile definition:

  ```cmake
  # CMakeLists.txt: empty unless the release build passes -DRAVENSIGHT_KEY=...
  set(RAVENSIGHT_KEY "" CACHE STRING "Ravensight public key, set only by release builds")
  target_compile_definitions(my_game PRIVATE RAVENSIGHT_KEY="${RAVENSIGHT_KEY}")
  ```

  ```cpp
  config.ingest_key = RAVENSIGHT_KEY;  // empty in every build but a release
  config.optional = true;               // no warning in development builds
  ```

* **`Consent::opt_in`** sends nothing until the player says yes: no device
  id is made, and not even the settings check is sent, before
  `client.set_tracking_enabled(true)`. The yes is saved in the state file
  (`opt_in=true`), and `set_tracking_enabled(false)` replaces it with the
  opt-out. `Consent::opt_out`, the default, keeps the 0.2.0 behaviour.
  Events tracked before the yes are dropped (`track()` returns false), not
  held for later; events tracked right after it are queued while the
  settings check runs. `device_id()` is empty before the first yes. Saying
  no again stops everything but keeps the device id; to forget it too,
  call `reset_device_id()`.
* **`distribution`** is a short label of your own, such as
  `"native-release"`, `"itch-demo"` or `"source-build"`, sent on the session
  so you can tell builds apart. It is not sent when empty.
* **`rs_event_id`** is added to every event's data: the first 16
  characters of the device id, the start time in hex, a random 8 hex
  character value made once per client from the operating system's random
  source, and a counter. It stays with the queued event, so an event sent
  again after a failure carries the same id and the server can recognise
  it. The queue is in memory only; it is not saved between launches.
* **Size cap.** An event whose data is over 8,192 bytes as JSON is dropped
  before it is queued: `track()` returns false, `stats().dropped` counts
  it, `stats().last_error` is `event_too_large`, and one warning is logged
  for the run.
* **A refused key ends the run.** See `invalid_key` in
  [Status and reasons](#status-and-reasons). A later
  `set_tracking_enabled(true)` saves the choice and restarts nothing.

## Compatibility

| ravensight-cpp | C++ | API | Notes |
| --- | --- | --- | --- |
| 0.2.0 | C++17, CMake 3.16, libcurl | `/api/v1` | The shared SDK contract. |
| 0.3.0 | C++17, CMake 3.16, libcurl | `/api/v1` | Public builds. `gt_pub_` keys, the `distribution` field and recognising a resent `rs_event_id` need the API's public key support; an API without it ignores `distribution` and stores `rs_event_id` as an ordinary property. |

## About your ingest key

The `gt_live_...` key is publishable. It is safe to ship inside a build: it
can open sessions, read the tracking kill switch and read this game's design
suggestions. It cannot read analytics, read feedback or touch your account.
Rotate it from the dashboard at any time.

## How delivery works

The client follows the Ravensight delivery contract, so an event survives
a lost connection, a crash, a kill and a build update.

* **Batching.** `track` only queues. The worker sends on its 5 second
  timer, as soon as 50 events are queued, on `flush()` and at shutdown, up
  to 50 events per request (the server limit), until the queue drains.
* **Captured errors last.** Automatic error captures queue behind every
  gameplay event (your own `track_error` counts as gameplay). At the cap the
  oldest capture goes first, whichever event is coming in; a capture never
  pushes out a gameplay event (with no capture queued, an incoming capture
  is dropped), and a capture in a batch already in flight is never evicted.
  An error's `rs_trail` is never written to the queue file.
* **Persisted queue.** Unsent events are kept in
  `queue-<16 hex>.json` in the storage directory (64-bit FNV-1a of the
  ingest key), written atomically through a temporary file within about a
  second of a change and right after every acknowledgement, and deleted
  when the queue is empty. The next launch reads it and sends what is
  left. At most `max_queue_size` (500) events are kept, oldest dropped
  first, and events older than 89 days are dropped when the file is read.
  `persist_queue = false` keeps the queue in memory only. Never written
  during a playtest run, and deleted on an opt-out or a device id reset.
* **Original session, build and platform.** Each event carries its own
  timestamp in milliseconds, set when it was tracked. The file stores, per
  group, the `origin` the session answer gave (an opaque signed stamp of
  that session, build and platform). An event sent under a later session
  carries that origin, so the server files it under the run it happened
  in. The stamp is kept only in the queue file, never logged or sent
  anywhere else.
* **Removal.** An event leaves the queue, and the file, only on a `2xx`
  answer for its request or a `400` that names it by `index`.
* **Event ids.** Every event carries `rs_event_id`, kept across resends,
  so a resend after a lost answer is recognised as a duplicate (within the
  key's duplicate window, 24 hours by default).
* **Answers.** `400` with an `index` drops that event; `400
  batch_too_large` and `413` halve the batch, down to one event, which is
  then dropped; any other `400` drops the request's events. A `401`
  (including `signature_required`, `signature_invalid` and
  `signature_expired`) opens a new session once and resends with the same
  ids; a second `401` in a row waits for the backoff. A `403` stops sending
  for the run and keeps the events in the file for the next launch. A
  `415` on a compressed body resends uncompressed. `429`, or `503` with
  `Retry-After`, waits exactly `Retry-After`. Anything else (no network, a
  timeout, a `5xx`) keeps the events and backs off.
* **Backoff.** 10 seconds, doubling to a 5 minute ceiling, each wait
  multiplied by a random factor in [0.5, 1) so devices that failed together
  do not retry together. Reset after any success. `flush()` and shutdown
  cut a backoff short, never a `Retry-After`.
* **Compression.** A body of 1,024 bytes or more is sent gzip compressed
  (`Content-Encoding: gzip`) when the library was built with zlib, which
  CMake finds where libcurl is installed. Without zlib, bodies go plain.
* **Signed requests.** When the session answer carries `signing` (public
  `gt_pub_` keys), every batch is signed: `X-Ravensight-Timestamp` and
  `X-Ravensight-Signature: v1=<HMAC-SHA256>` over the uncompressed body,
  with the device clock corrected by the server's time. The secret is kept
  in memory only. Signing proves the request came from code holding that
  session's secret; it does not prove the build is unmodified.
* **Size.** An event whose data is over 8 KB as JSON is dropped before it
  is queued, with one warning. An error event's message (200), stack
  (2,000) and trail (1,500) count one byte a character, as the server
  counts them.
* **Kill switch.** `GET /settings` is read once, when the client first may
  send. If the server has tracking off for your game, nothing is sent.

## Ads and attribution

```cpp
// An impression with revenue, in micros of the currency: 0.0015 USD.
client.track_ad_revenue("admob", "rewarded", "level_end", "1500", "USD");

// From a mediation callback, without linking the mediation SDK here.
client.track_ad(ravensight::ad_from_applovin_max(revenue, network_name, format_label, placement));
client.track_ad(ravensight::ad_from_admob(value_micros, currency_code, ad_source_name, "rewarded", "shop"));
client.track_ad(ravensight::ad_from_ironsource(revenue, ad_network, ad_unit, placement));
client.track_ad(ravensight::ad_from_topon(publisher_revenue, currency, network_name, ad_type, placement));

// Clicks, rewards and failures carry no revenue.
client.track_ad({"admob", "rewarded", "rewarded", "level_end", "", ""});

// Where the install came from, once per install.
client.set_attribution({"store_referrer", "", "spring", "", "", 0});
```

* Revenue is a digit string of micros, never a float. A mediation double is
  formatted to decimal text and converted on its digits, rounding half up
  (`ravensight::micros_from_double`, `ravensight::micros_from_decimal_string`).
* One currency per event, as the mediation SDK reported it. Never converted.
* Revenue is sent only on `shown`. Revenue without a three letter currency,
  or on another result, is refused locally and nothing is sent.
* Mediation format labels map to `banner`, `interstitial`, `rewarded`,
  `native`, `app_open` or `other` (`ravensight::map_ad_format`).
* `set_attribution` sends one `rs_attribution` event per install and saves
  a flag beside the device id; a device id reset forgets it. Pass
  `client.device_id()` to an attribution partner as its customer user id if
  you use one.

The server must know the `rs_ad_` and `rs_attr_` keys before a public key
accepts them: use these helpers only with a server release that has them.

## Threading contract

* The `Client` owns one background worker thread. Every network request,
  including feedback and suggestions, happens on that thread.
* `track`, `flush`, `set_enabled`, the getters and `stats` are thread safe
  and never block on the network. They take a short internal mutex, so they
  are safe to call from your game loop. `set_tracking_enabled` and
  `reset_device_id` also write a small file on the calling thread.
* `flush_and_wait` and `shutdown` block the calling thread.
* The position getter given to `sample_positions` runs only inside
  `tick()`, on the thread that calls it (your game's thread), without the
  client's lock held, so it may read game state and call the client.
* Callbacks (`submit_feedback`, `fetch_suggestions`, `log`, `on_status`)
  run on the worker thread, except a local refusal, which calls back at
  once on the calling thread. Do your own marshalling if you need them on
  your main thread, keep them quick, and do not call `shutdown` from inside
  one. `flush_and_wait` called from a callback runs inline instead of
  deadlocking.
* The `Client` must outlive its callbacks; destroying it joins the worker,
  so no callback runs after the destructor returns.

## Architecture

```
include/ravensight/
  ravensight.hpp       umbrella header, include this one
  client.hpp           Client, Config, Field, Status: the public API
  queue.hpp            Queue: the protocol state machine, clock injected
  transport.hpp        Request, Response, the Transport seam
  curl_transport.hpp   the built in libcurl transport
  json.hpp             small JSON writer and reader
  error_capture.hpp    LogLevel, ravensight::log and log_sink
  playtest_control.hpp PlaytestControl: the playtest pause hook
  version.hpp          RAVENSIGHT_VERSION
src/
  storage.hpp/.cpp     storage directory, files, SHA-256, random bytes
  error_capture.hpp/.cpp  scrub, caps, trail, crash records, terminate and
                       signal hooks
  playtest_core.hpp    the pause hook's rules: control string, handshake,
                       time core, line protocol (no sockets)
  playtest_control.cpp the pause hook's non-blocking loopback socket
```

`Queue` makes every batching, backoff and retry decision as a pure function
of its state plus a caller supplied clock reading. It has no libcurl, thread
or timer dependency, which is what lets the unit tests drive every retry
path deterministically. `Client` wires it to a real clock, a worker thread
and a `Transport`; hand it a fake transport and you can test the whole
protocol without a network.

## Running the tests

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

The suite (`tests/`) runs with a fake transport and temporary directories:
no network, and nothing written to your real storage directory. It covers a
disabled start making no request, the saved opt-out across two clients,
reset, refused keys, the kill switch, `Retry-After`, the 400 split, the 50
event batch and 500 event cap, `api_url` forms, feedback validation, the
playtest path, the session hand-off, acknowledgment by sequence and the
lifecycle once-guards, plus the public build rules: an inert client with no
key, opt-in before and after the yes, `distribution` on the session body,
the backoff jitter bounds, the `rs_event_id` shape, resend and relaunch,
and the 8,192 byte cap. Error capture is covered by the shared scrub vectors
(`tests/fixtures/scrub-vectors.json`, copied from the platform's contract),
the caps, the trail, the boot hold, the game's switch, queue order, the 413
split, a saved crash sent once, and, on POSIX, a forked child that really
throws an uncaught exception and really raises a signal.

## Device id and storage

The SDK makes a random device id, `dev_` plus 32 hex characters from 16
bytes of the operating system's random source, and saves it so the same
install is the same player across launches. It is saved only once the
client is enabled and the player has not opted out. By default it lives in
a per user directory named after your ingest key:

| Platform | Default storage directory |
| --- | --- |
| Windows | `%APPDATA%\ravensight\<hash>` |
| macOS and iOS | `~/Library/Application Support/ravensight/<hash>` |
| Linux and others | `$XDG_DATA_HOME/ravensight/<hash>`, else `~/.local/share/ravensight/<hash>` |

`<hash>` is the first 12 hex characters of the SHA-256 of the ingest key.
Set `config.storage_dir` (or `device_id_file` and `state_file`) on
platforms with no `HOME` or `APPDATA`, such as Android or consoles. If no
directory can be created, the SDK logs one warning and keeps the id in
memory for the run, so each launch counts as a new player.

No hardware identifier, advertising id, IP based fingerprint or personal
data is collected by the SDK itself. Only the events you choose to send
leave the machine, plus, when you set them, these optional device fields
on the session:

| Field | What | Source |
| --- | --- | --- |
| `device.model` | device model name, never a serial | you pass it; the SDK does not probe |
| `device.os_version` | OS version only, without the OS name | you pass it |
| `device.gpu` | GPU renderer or adapter name | you pass it |

Each is trimmed, kept to printable characters and cut to 128 characters;
an empty field is not sent. Country is never sent by the SDK.

The storage directory also holds the queue file
(`queue-<16 hex>.json`, 64-bit FNV-1a of the ingest key), `attribution_sent`,
the config cache, and error capture's crash records.

**Keep it out of backups.** The queue file holds scrubbed error captures and
origin stamps (a credential for an earlier session of this device), and the
device id is per install. The library does not mark files itself. On a
platform that backs up app data (iCloud or iTunes on iOS and macOS, Auto
Backup on Android, console save sync), exclude the whole storage directory:
on Apple set `NSURLIsExcludedFromBackupKey` on it, on Android add
`<exclude domain="file" path="..."/>` for it to your backup rules (or set
`storage_dir` to a path under `getNoBackupFilesDir()`), and keep it out of
any cloud save set.

## Opting out and resetting

```cpp
client.set_tracking_enabled(false);  // saved at once; nothing more is sent
client.set_tracking_enabled(true);   // back on, also saved

std::string fresh = client.reset_device_id(); // new identity, queue cleared
```

`set_tracking_enabled(false)` writes the choice to `state_file` before it
returns, clears the queue and stops all sending. Every later `Client` built
with the same storage reads it at construction, and a saved opt-out wins
over `enabled = true`: such a client makes no request of any kind. To save
the choice before a client exists (a first run settings screen, say), call
the free function with the config you will build the client from:

```cpp
ravensight::set_tracking_enabled(config, false);
```

`reset_device_id()` makes and saves a new id, clears the queue and drops the
session, so nothing links the old id to the new one. If you supply your own
`config.device_id`, the new id lasts for the run only.

`set_enabled(false)` is a runtime switch for your own logic (a level
editor, a debug build). It also stops sending, but it is not saved.

A game that sends gameplay events and nothing else can declare Device ID and
Product Interaction as not linked to the player and not used for tracking,
and needs no tracking permission prompt. The row by row answers for the App
Store and Google Play forms are at https://ravensight.io/docs/#privacy-label.

## Identify players who sign in

If your game has its own accounts, tell the client who signed in, so one
person on two devices, or before and after sign-in, counts as one player:

```cpp
client.identify(account.analytics_id());   // after your own sign-in succeeds: a random id stored with the account
client.reset_identity();                   // on sign-out
```

- **Pass a random, high-entropy id**, such as a random UUID or a random
  analytics id you make once for each account and store with it, never a
  sequential database key, an email, a name or a handle. Your game's salt
  reaches every copy of the game, so anyone could hash 1, 2, 3 and onward
  and match a guessable id; a random one cannot be guessed. The hash is
  still a pseudonymous identifier for the player: declare it in your game's
  privacy notice.
- **What is sent:** a salted hash of the account id (HMAC-SHA256 with your
  game's own salt, which the session answer gives the client) and the
  session token, once per session. The raw account id is never sent and
  never written to disk; emails and names are never sent.
- **Checked on the device:** the id must not be empty, must be at most 256
  bytes of UTF-8 and must not contain `@`, so an email or a handle is
  refused. It is used exactly as given (never trimmed). A refusal returns
  `false`, logs one line and changes nothing.
- **Remembered:** only the hash and the salt are saved, in a file named
  `identity` beside the device id, so the next launch identifies its
  session without another call. `is_identified()` says whether one is set.
- **`reset_identity()`** on sign-out forgets it and switches to a fresh
  device id, exactly like `reset_device_id()`, so the next player on this
  device is not linked to the account. `reset_device_id()` alone keeps it.
- **Signing in as another account** calls `reset_identity()` for you first.
- **Consent:** without a key, or with `Consent::opt_in` before the yes, the
  id waits in memory and nothing is sent. The player's opt-out
  (`set_tracking_enabled(false)`) forgets it; your own switch,
  `set_enabled(false)`, keeps it and identifies again when turned back on.
  A playtest run keeps it in memory and sends nothing.
- **Cost:** one event on your usage meter per identified session. The call
  runs on the worker after queued events and never delays them.

A game that calls `identify` links its data to the player's account:
answer the store privacy forms that way.

## Campaign links

A Ravensight campaign link (`https://go.ravensight.io/...`) that points at
a web page adds `rs_link=<link id>` to the address it redirects to. The
client sends that id once, as `campaignLink`, with the first session it
opens for the player. The server keeps it only when it names a link of the
same game, then counts the player and the session on the Campaign links
page, by link, and the players open in Player insights.

The web is not a supported target for this SDK, so a game passes the id
on itself. A native build cannot see how the game was opened, so pass it on
from the handler that already receives the address: your deep link,
universal link or App Link handler, or the install referrer. Point the
link at your own https page, which is also your universal link or App
Link, and the address the game receives carries `rs_link`:

```cpp
// url: the address that opened the game, for example
// https://play.example.com/open?rs_link=64b0000000000000000000a1
void on_open_url(ravensight::Client& client, const std::string& url) {
    const std::string address = url.substr(0, url.find('#'));
    const std::size_t query = address.find('?');
    if (query == std::string::npos) return;
    const std::string params = address.substr(query + 1);
    for (std::size_t start = 0; start < params.size();) {
        std::size_t end = params.find('&', start);
        if (end == std::string::npos) end = params.size();
        if (params.compare(start, 8, "rs_link=") == 0) {
            client.set_campaign_link(params.substr(start + 8, end - start - 8));
            return;
        }
        start = end + 1;
    }
}
```

`set_campaign_link` returns true when the id is a link id (24 hex
characters, any case) and is now waiting, and false for anything else,
which changes nothing. A later valid call replaces one still waiting. Call
it before the first session when you can; a call after that goes with the
next session the client opens.

- **Once:** a failed session keeps the link for the next attempt. Once the
  server accepts a session that carried it, it is forgotten, and later
  sessions (a renewal, a new device id) carry none.
- **Consent:** the same as everything else. With `Consent::opt_in` it waits
  for the player's yes and goes with the first session after it. An opted
  out player, a client with no key, a playtest run and a session opened with
  a join token send nothing.
- **Nothing stored:** it is held in memory only, never written to disk. The
  id is one your studio created, not personal data.

## Telling players

You do not need a permission prompt, but saying what the game sends is good
manners. A paragraph your game can show, in a settings screen or on its
store page:

> This game sends anonymous gameplay events (what happens in the game, never
> who you are) to Ravensight so we can improve it. You can turn this off in
> Settings at any time.

And the toggle behind "turn this off":

```cpp
// an "Analytics" switch in your settings screen
void set_analytics(ravensight::Client& client, bool on) {
    client.set_tracking_enabled(on);   // remembered across launches
}

// a "Forget me" button: a fresh random identity from now on
void forget_me(ravensight::Client& client) {
    client.reset_device_id();
}
```

## Dedicated servers

A game server can share the player's session, so its events land in the
same session as the player's own instead of counting a second player. The
player's client reads its token and sends it to your server however your
game talks to it:

```cpp
// player's game client
std::string token = client.session_token(); // empty until a session opens
```

The server passes it as `join_token`; it is sent once, as `joinToken`, when
the server's client opens its session. The server answers with a session
that shares the player's analytics session and device id (the body's
`deviceId` is ignored for a join):

```cpp
// dedicated server, one client per player connection
ravensight::Config config;
config.ingest_key = "gt_live_your_key";
config.device_id = player_device_id;         // used only if a plain session is needed
config.join_token = token_from_player;
config.track_lifecycle_events = false;       // the player's client sends those
ravensight::Client server_client(config);
server_client.track("match_result", {{"won", true}});
```

If the server refuses the token (`401 invalid_join_token`), the client opens
a plain session instead and records `invalid_join_token` in
`stats().last_error`. A session opened later (after the joined one expires)
is a plain one too. The session id itself is never computed on the client.

## Playtest

During a Ravensight Playtest run the runner gives the build a token. The
client reads it, first found wins, from `config.playtest_token` and
`config.playtest_run_id`, then the environment variables
`RAVENSIGHT_PLAYTEST_TOKEN` and `RAVENSIGHT_PLAYTEST_RUN_ID` (plus
`RAVENSIGHT_PLAYTEST_JOB_ID` and `RAVENSIGHT_PLAYTEST_PERSONA`, used only as
event tags), then the command line, which only your `main` can see:

```cpp
int main(int argc, char** argv) {
    ravensight::Config config;
    config.ingest_key = "gt_live_your_key";
    // --ravensight-playtest-token=... and --ravensight-playtest-run-id=...
    ravensight::apply_playtest_args(config, argc, argv);
    ravensight::Client client(config);
    // ...
}
```

With a token the client:

* uses `pt-<run id>` as the device id, in memory only, and never reads or
  writes the saved id or opt-out;
* sends the token in `X-Ravensight-Playtest` on every request, and tags
  every event with `synthetic`, `pt_run`, `pt_job` and `persona`;
* ignores the player's saved opt-out, and treats `set_tracking_enabled`
  and `reset_device_id` as no-ops that log one line;
* stops for the run on `403 playtest_job_closed` (`playtest_job_closed`) or
  `403 invalid_playtest_token` (`session_failed`), clearing the queue.

A token without a run id never runs as a real player: the client stops for
the run with `session_failed` and logs once.

### Pause hook (time control between decisions)

A playtester's model takes a while to decide, and a live game keeps running
meanwhile. The pause hook lets the playtest runner stop the game's clock
between decisions, slow it down, or run it for an exact stretch of game time.

Plain C++ has no engine clock the SDK could stop, so it does not pause your
game by itself. It hands your game the scale to run at, and your game applies
it. Create one `ravensight::PlaytestControl` at startup, register a handler
before the first `tick`, call `tick` once a frame and multiply your
simulation's delta time by `time_scale()`:

```cpp
#include <ravensight/playtest_control.hpp>

ravensight::PlaytestControl playtest;   // off unless the runner launched the game
double game_speed = 1.0;
playtest.set_time_handler([&](double scale) {
    game_speed = scale;   // 0 paused, 0 < scale <= 1 slowed or normal
    return true;          // false refuses the change
}, /* unscaled_time_stops = */ false);

while (running) {
    double real_ms = frame_milliseconds();
    playtest.tick(real_ms);              // never blocks
    update(real_ms * game_speed);        // or real_ms * playtest.time_scale()
    render();
}
```

* **A game that does not register a handler is not paused.** Its hello tells
  the runner it cannot be paused (`pause_mode` `none`, `unscaled_time`
  `unknown`, no capabilities, whatever `unscaled_time_stops` says), and the
  run plays it in real time exactly as before. With a handler the hello says
  `pause_mode` `callback`. `time_scale()` still works for a game that
  only reads it, but only the handler says the game applies it.
* Pass `true` for `unscaled_time_stops` only when nothing driven by real
  time (UI animation, timers on the wall clock) moves while the scale is 0.
  The run's report states it.
* It starts only when `RAVENSIGHT_PLAYTEST_CONTROL`,
  `RAVENSIGHT_PLAYTEST_TOKEN` and `RAVENSIGHT_PLAYTEST_RUN_ID` are all set
  (the runner sets them when it launches the game), on Windows, macOS or
  Linux. A player's build never has them, so it never opens a socket. The
  command line does not turn it on. Switch it off with
  `PlaytestControlOptions::playtest_control = false`.
* It needs no ingest key and sends nothing to Ravensight. It connects only
  to the runner on `127.0.0.1`, and both sides prove they hold the launch's
  secret before any command is obeyed; the secret itself never crosses the
  socket and is never logged.
* A pause always ends: with no word from the runner for the pause's time
  limit (30 seconds by default), and at once if the runner goes away, the
  game gets its own speed back. The handler is called once with the new
  scale, and the pause ends whatever it returns: `time_scale()` is the
  running scale again and the run records whether your handler refused. A
  refusal only keeps the state as it was when the runner itself asked.
* The handshake's challenge comes from the operating system's
  cryptographic random source (`BCryptGenRandom` on Windows, `getentropy`
  on macOS and Linux, else `/dev/urandom`). If none works the hook stays
  off.
* Not thread safe: construct it, register the handler and call `tick` on
  the game thread.

### 3D view for the playtest

The playtest runner can check a 3D game for the player stuck on geometry or
falling out of the world, the camera inside a wall or upside down, and moves
that go nowhere. It needs your game's own numbers, so this is opt in: register
a view provider next to the time handler, before the first `tick`.

```cpp
playtest.set_view_provider([&]() -> std::optional<ravensight::View3d> {
    if (!camera) return std::nullopt;            // no 3D view right now
    ravensight::View3d view;
    view.camera_position = {cam.x, cam.y, cam.z};
    view.camera_forward = {fwd.x, fwd.y, fwd.z}; // any length, sent as unit
    view.camera_up = {up.x, up.y, up.z};
    view.obstructed = camera_inside_geometry();  // solid within the near plane
    view.obstructed_by = "Wall_03";              // optional
    view.player = ravensight::View3dPlayer{"Player", {px, py, pz}, {vx, vy, vz},
                                           /* grounded = */ true, /* against_wall = */ false};
    view.world = ravensight::View3dWorld{{-30, -1, -30}, {30, 12, 30}};  // optional level bounds
    view.game_paused = pause_menu_open;          // your own pause, not the runner's
    return view;
});
```

* Metres, with Y up. `player` and `world` are optional; without `world`
  there is no "fell out of the world" check.
* The runner asks only when the hello offered the view: a provider was
  registered when the game connected and a time handler was registered too
  (a game the runner cannot pause offers nothing). Pass an empty function to
  switch the view off.
* Only the local runner that launched the game reads it, over the same
  loopback channel. Nothing is sent to Ravensight, and nothing is read on its
  own: the provider runs on the game thread inside `tick`, only when the
  runner asks.
* The SDK checks what you return: a view with a number that is not finite or
  is above 1,000,000 in size, or a direction shorter than 0.000001, is sent as
  no view. Numbers are rounded to 3 decimals, names lose control characters
  and are cut to 64 characters. A provider that throws answers no view.

### Game frames for the playtest

The playtest runner has to see your game. It can take a screenshot of the
window, but on some systems that needs a permission the person running the
playtest may not have given. Your game can hand the runner its own frames
instead: register a frame provider next to the time handler, before the
first `tick`.

There are two forms. `set_frame_provider` answers at once: it returns a
`ravensight::Frame` (the PNG's width, height and bytes) or `std::nullopt`.
`set_deferred_frame_provider` is for a game that can only read its screen
later in its frame loop, after drawing: the SDK hands it a callback, and the
game calls that callback once with the frame when it has it. The answer goes
to the runner on the next `tick`.

With raylib, read the screen after drawing and before `EndDrawing`:

```cpp
#include <raylib.h>
#include <rlgl.h>
#include <ravensight/playtest_control.hpp>

std::optional<ravensight::Frame> read_screen() {
    rlDrawRenderBatchActive();   // draw what raylib has batched so far
    Image image = LoadImageFromScreen();
    int size = 0;
    unsigned char* png = ExportImageToMemory(image, ".png", &size);
    std::optional<ravensight::Frame> frame;
    if (png && size > 0) frame = ravensight::Frame{image.width, image.height, {png, png + size}};
    if (png) MemFree(png);
    UnloadImage(image);
    return frame;
}

ravensight::FrameCallback frame_wanted;
playtest.set_deferred_frame_provider([&](ravensight::FrameCallback deliver) {
    frame_wanted = std::move(deliver);   // the runner asked: send the next drawn frame
});

while (!WindowShouldClose()) {
    playtest.tick(GetFrameTime() * 1000.0);
    update(GetFrameTime() * playtest.time_scale());
    BeginDrawing();
    draw_game();
    if (frame_wanted) {
        auto deliver = std::move(frame_wanted);
        frame_wanted = nullptr;
        deliver(read_screen());
    }
    EndDrawing();
}
```

* raylib keeps shapes and text in a batch until `EndDrawing`, so without
  `rlDrawRenderBatchActive()` the image shows only the cleared background.
* Your game keeps drawing while the runner holds it paused, so frames work
  while paused and taking one does not run game time.
* Send the whole drawable area at its pixel size, as the player sees it. On
  a high density display with `FLAG_WINDOW_HIGHDPI` that is the render size
  (for example 1280 by 720 for a 640 by 360 window), which
  `LoadImageFromScreen` already gives.
* The runner asks only when the hello offered frames: a provider was
  registered when the game connected and a time handler was registered too
  (a game the runner cannot pause offers nothing). Pass an empty function to
  switch frames off. Registering one form replaces the other.
* The SDK sends no frame when the provider gives nothing, throws, gives an
  image with a side outside 1 to 16,384 pixels, no bytes or more than
  16,777,216 bytes, or when a deferred provider has not answered within 2,000
  ms of the real time passed to `tick`. A callback called after that, or
  called twice, is ignored.
* Call the callback on the game thread, the thread that calls `tick`.
* Only the local runner that launched the game reads the frames, over the
  same loopback channel, in pieces of 36,864 bytes. Nothing is sent to
  Ravensight, and no frame is taken unless the runner asks.

## License

MIT. Copyright 2026 Reality Software Entertainment.

### Player Reports with screenshots (0.3.1)

Player Reports are separate from lightweight feedback and synthetic playtest artifacts.
Prepare a report only after showing the player the screenshot and obtaining permission.
Pass already encoded PNG, JPEG or WebP bytes (at most 1,000,000 bytes); the SDK does not
capture the desktop. The server sanitizes accepted images and produces thumbnails.

```cpp
// encoded_image is a binary std::string; preserve embedded NUL bytes.
auto report = client.prepare_report("game-generated-stable-id", "Door blocks the player",
                                    "bug", encoded_image);
if (report) {
    client.submit_report(report, [](const ravensight::ReportResult& result) {
        // result.ok && result.status == "processing": accepted, not delivered yet.
        // result.status == "complete": result.report_id identifies the inbox report.
        // Marshal worker callbacks to your game thread before changing UI.
    });
}
// Explicit actions, retaining the SAME report handle:
client.report_status(report, on_result);
client.submit_report(report, on_result); // explicit retry, stable content and submission
client.cancel_report(report, on_result);
```

Preparation copies the image, payload and capture time and makes no network request.
The first submission pins the session; identity changes, opt-out and synthetic sessions
prevent sending. Failed uploads never silently send text instead. There are no automatic
report retries or polling. A retry reuses the existing receipt and successful upload;
an expired session is not silently replaced. Keep the handle until completion/cancellation,
then release it. Handles are in-memory and tied to the original Client instance.

An image report reserves 20,001 weighted events (20,000 image + 1 report); text-only
reports use 1 event. Charges, processing, cancellation and refunds are server-authoritative.
An upload/finalization error is not proof that a report was uncharged: explicitly poll or
cancel the same handle. Enable the Player Reports backend and worker before integration.
The storage upload uses HTTPS multipart with no ingest, session or playtest credentials.
Screenshot uploads only go to Ravensight's own file host (or today's storage host until
the switch), and any other address is refused before anything is sent, with `invalid_upload`.
Uploads never follow a redirect: a redirect answer is a failed upload (`upload_failed`). The
built in transport never follows one.

Custom transports: a transport you supply must not follow redirects. Return a 3xx answer as it is, and the upload fails. Send a screenshot upload only to the address the SDK passes in, which the SDK has already checked against Ravensight's own file host; never rewrite or replace that address.

## Contributing

Install the local checks once per clone: `git config core.hooksPath .githooks`. The pre-push hook then runs this repository's tests before every push, with a time limit, and refuses the push if they fail. CI runs nightly and on demand, not on pushes or pull requests, so this hook is where a change is checked first.
