# Changelog

All notable changes to this library are documented here.

## [0.8.0] - 2026-12-03

### Added

* Game frames for the playtest: `PlaytestControl::set_frame_provider`
  (returns a `ravensight::Frame` now) or `set_deferred_frame_provider`
  (hands the frame back later through a callback, for a game that reads its
  screen after drawing). With a provider and a time handler the hello offers
  `frame`, and the runner sees the game through the PNGs the game takes
  itself, sent in chunks of 36,864 bytes, so it needs no screen capture
  permission. A provider that gives nothing, throws, gives an image over the
  limits or nothing within 2,000 ms answers no frame. Read only by the local
  runner; nothing is sent to Ravensight. Checked against the `frame` section
  of `pause-hook-vectors.json`.
* An opt-in 3D view for the playtest: `PlaytestControl::set_view_provider`
  with `ravensight::View3d` (camera, optional player and level bounds, in
  metres with Y up). With a provider and a time handler the hello offers
  `view3d`, and a `state` request with `view3d: true` answers the checked,
  rounded view, or `null` when there is none or the provider throws. Read
  only by the local runner; nothing is sent to Ravensight. Checked against
  the `view3d` section of `pause-hook-vectors.json`.
* The playtest pause hook: `ravensight::PlaytestControl`
  (`<ravensight/playtest_control.hpp>`). During a playtest run it lets the
  runner pause, slow down or step the game's clock between the playtester's
  decisions. Plain C++ has no engine clock, so the game registers a handler
  with `set_time_handler` and applies the scale it is given; a game without a
  handler advertises no capabilities and is played in real time as before.
  Off unless the runner's three playtest variables are set, desktop only,
  loopback only, mutual HMAC-SHA256 handshake (the launch secret never
  crosses the socket), and every pause times out and resumes on its own.
  The core is a port of the Unreal plugin's engine-free core, checked
  against the shared `pause-hook-vectors.json` and over a real loopback
  socket.
* The pause hook's hello says `pause_mode: "none"`, `unscaled_time:
  "unknown"` and no capabilities when the game registered no handler. A
  pause that times out, or a runner that goes away, now always resumes the
  game, even when the handler refuses or throws; the `auto_resumed`
  notification says `handler_refused`. The handshake challenge uses only the
  operating system's cryptographic random source, never a weaker fallback.

## [0.7.0] - 2026-11-29

Sampled positions for Level heatmaps.

### Added

* `Client::sample_positions(PositionGetter)` and
  `Client::stop_sampling_positions()`. The client reads
  `positionSampling.intervalSeconds` from the settings and session answers
  (2, 5, 10, 30 or 60; absent, 0, 1 or anything else is off) and, every
  interval, sends one `rs_position` event with data
  `{ rs_kind: "position", rs_x, rs_y, level }` through `track()`.
* `Client::tick(dt_seconds)` drives sampling from the game's loop, so the
  getter runs on the game's thread, never on the worker. A changed interval
  starts the wait again; 0 stops it.
* `Client::set_backgrounded(bool)`: nothing is sampled while the game says
  it is in the background.
* At most 3,600 samples a session (`max_position_samples`), counted again
  when a new session opens. Nothing without a key, before consent or while
  the client is not collecting. A getter that throws or returns a bad
  position sends nothing and logs one warning for the run.
* `Client::position_sample_interval()` and
  `Client::is_sampling_positions()`.

Scrub contract version 8.

### Fixed

* A URL loses its query and fragment wherever it sits: after the other
  rules, a last pass takes the scheme as the whole word before `://`, so
  `1.https://`, `9https://`, `x_https://`, a scheme joined to a letter
  outside ASCII and a placeholder before `://` count too. A URL nested in
  another URL's path loses its `user:password@`. Every scrub rule is now a
  linear scan instead of a regular expression, so a long hostile line can
  no longer exhaust the stack.
* IPv6 short forms that end in an IPv4 address (`::ffff:1.2.3.4`,
  `::1.2.3.4`) become one `[ip]`, like `::1` and `fe80::1` already did, and
  a full eight-group address is `[ip]` with or without a digit.
* An email address glued to the end of one already scrubbed
  (`a@b.com+c@d.com`) becomes `[email]` too, as on the server. The email
  rule itself is unchanged from version 7.
* Whitespace is the server's: a no-break space or an ideographic space ends
  a URL query, and `Bearer` followed by a no-break space is still a token.
* `tests/fixtures/scrub-vectors.json` is version 8 (132 cases), and the
  tests run its 51 timing cases: 100,000 characters each, scrubbed inside
  the 3 second limit in Debug and Release builds.

### Changed

* Screenshot uploads only go to Ravensight's own file host (or today's
  storage host until the switch), and are refused before sending otherwise,
  with the existing `invalid_upload` result. The check is the shared upload
  host check, version 1: an exact `https://` address with a plain host name,
  no user name, port, fragment, backslash, space or letter outside ASCII.
* Uploads never follow a redirect: a redirect answer is a failed upload
  (`upload_failed`). A custom `Transport` must not follow redirects either;
  the built in one never does.

## [0.6.1] - 2026-11-28

Scrub contract version 7 and the shared log severity mapping.

### Fixed

* Scrubbing (contract version 7): a run of 32 or more of
  `A-Z a-z 0-9 + / = _ -` is `[token]` with or without a digit, unless it is
  a code name in a call or member place (followed by `(` or ` (`, or right
  after `.` or `::`) or a path. A path needs a leading `/` or a real
  extension after it (a dot, 1 to 6 letters or digits, then the end or a
  character outside the run alphabet), and every piece made of plain words under 32
  characters whose digits sit at the end, with no doubled, leading or
  trailing `_` or `-`. A `(` followed by a combining mark is not a call. So
  digit-free secrets and secrets shaped like paths are no longer sent.
* A URL loses `user:password@` up to the last `@` before its path, and a
  home folder with an empty name (`C:\Users\/...`) becomes `~`, as on the
  server.
* A Windows home folder is scrubbed after any character, as on the server
  (`1C:\Users\ann\...` becomes `1~\...`).
* Scrubbing no longer runs a rule whose required character is absent from
  the text (`://` for URLs and so on), and the email rule is a linear scan
  instead of a regex, so a long run of letters is no longer rescanned from
  every position. The output is unchanged. The URL, token, home folder and
  IP rules are still regexes and only run when their character is present.
* `ravensight::log` and `log_sink()`: a line at `LogLevel::error` is sent
  with `rs_severity: "error"` (was `"warning"`), and a `critical` line with
  `"critical"`, matching the Godot SDK.
* `tests/fixtures/scrub-vectors.json` is version 7 (70 cases), and each
  case is scrubbed twice to check idempotence.

## [0.6.0] - 2026-11-21

Implements the Ravensight identify contract (version 2). Needs a Ravensight
server whose session answer carries `identify.salt` and that offers
`POST /api/v1/identify`; against an older server identify does nothing.

### Added

* `Client::identify(account_id)`, `Client::reset_identity()` and
  `Client::is_identified()`. The id is checked on the device (not empty, at
  most 256 UTF-8 bytes, no `@`, never trimmed) and only its HMAC-SHA256 with
  the game's salt is sent, once per session, with the session token. The
  hash and salt are saved in an `identity` file beside the device id; the
  raw id is held in memory only until the salt is known.
* A different salt deletes the saved identity, a session answer with no
  salt drops a held id for the launch, signing in as another account resets
  first, and opt-out and consent withdrawn forget it. `set_enabled(false)`
  keeps it. A playtest run keeps it in memory and sends nothing.
* The contract's binding vectors in `tests/fixtures/identify-vectors.json`.
* Campaign links: `Client::set_campaign_link(link_id)` for a deep link, universal link,
  App Link or install referrer. The id goes once, as `campaignLink`, on the player's next
  `POST /session`.

## [0.5.0] - 2026-11-06

Implements the Ravensight delivery, ads and attribution, exposure and
device field contracts. Needs a Ravensight server that accepts origins, signatures, gzip bodies,
`rs_exposure` and the `rs_ad_*` and `rs_attr_*` keys; the hosted service at
ravensight.io runs one.

### Added

* **Persisted queue**, on by default (`Config::persist_queue`): queue file
  version 2, one per ingest key (`queue-<FNV-1a 64 hex>.json`), atomic
  writes, 500 events, 89 days, each group with its session's `origin`
  stored as received. Events tracked under an earlier session are sent
  with that `origin`.
* gzip of request bodies of 1,024 bytes or more when built with zlib.
* Request signing when the session answer carries `signing`: HMAC-SHA256
  over the uncompressed body, clock corrected by `serverTime`, secret in
  memory only. Passes every vector in `delivery-vectors.json`.
* `track_ad`, `track_ad_revenue`, `set_attribution`, `micros_from_decimal_string`,
  `micros_from_double`, `map_ad_format`, and mediation adapters for AdMob,
  AppLovin MAX, ironSource LevelPlay and TopOn that take callback values
  (no mediation SDK is linked).
* `Config::device` (`model`, `os_version`, `gpu`), sent on the session.

### Changed

* The queue file keeps `Event::automatic_error`, so captured errors stay
  behind gameplay events, and are evicted first, after a restart too.
* The queue rules agreed for every SDK: a capture in a batch in flight is
  never evicted, and an error's `rs_trail` is never written to the queue
  file (a restored capture goes without its trail).
* The README says where the queue file lives and how to keep the storage
  directory out of device backups.
* A temporary queue file a crash left mid-write is deleted on load, an
  empty queue, opt-out and id reset; a failed write or rename already
  deleted its own.
  Capture records keep unix seconds; their events are queued in
  milliseconds like every other.
* Event timestamps are unix milliseconds, set when the event is tracked.
* Exposure tagging follows the exposure contract: no tag until the first
  typed config read in a run, one `rs_exposure` event then, stopped
  experiments untagged, and a well-formed `rs_exp_` value from the game is
  kept (before, every event was tagged and game values were removed).
* Response handling follows the delivery contract: `400` with `index` drops
  that event, another non-split `400` drops the request's events, `413`
  splits, `415` resends uncompressed, one session reopen per `401`, and a
  `403` keeps the events on disk for the next launch.
* Backoff jitter is a factor in [0.5, 1) (was plus or minus 20 percent);
  `flush()` no longer cuts a `Retry-After` wait short.
* The 8 KB event check counts an error event's message, stack and trail
  one byte a character, as the server does (the anyKeyEventSize vectors).
## [0.4.0] - 2026-11-06

### Added

* **Automatic error capture**, on by default through `Config::error_capture`.
  Once a client has a key and consent it installs a chained `std::terminate`
  handler: an uncaught exception (type and `what()`) or a `std::terminate`
  call is written to a small file and sent on the next launch as one `error`
  event, `rs_source: "crash"`, `rs_severity: "critical"`.
* `ravensight::log(level, message)` and `ravensight::log_sink()`, the one
  host line that routes the game's log in: every line feeds the trail and an
  error or critical line is sent as `rs_source: "log"`, `rs_severity:
  "warning"`. `ravensight::parse_log_level` reads level names.
* `Config::install_signal_handlers` (off by default, POSIX only): a fatal
  signal that reaches the default action is recorded with async-signal-safe
  writes; a handler that was there before decides first, so a signal a
  runtime handles is never a crash. `SA_ONSTACK` with an alternate stack.
* The crash file is scrubbed before it is written and is readable by the
  owner only. With the Microsoft runtime the terminate handler is per
  thread: installed on the client's thread and the SDK worker.
* `client.set_error_capture(bool)` and `client.is_error_capture_active()`.
* The game's `errorCapture` switch from the settings and session answers;
  boot errors held (at most 5) until it is known.
* Device caps (30 a run, 3 per key, 6 a minute, 10 trails), the contract's
  scrub with the shared vectors, and the opt-in trail.
* A home folder scrubs as the whole name, spaces included, and
  `C:\Documents and Settings\<name>` is a home folder (scrub contract 5).

### Changed

* Gameplay events always stay ahead of captured errors in the queue; at the
  cap a captured error is dropped first.
* A `413` on a batch is handled like a `400`: split, then the one event is
  dropped, never retried as is.

## [0.3.1] - Unreleased (held)

- Add prepared Player Reports with bounded encoded screenshots, SHA-256, credential-free multipart upload, explicit status/cancel and stable retries.
- Reject stale identity/consent responses and synthetic reporting; retain processing receipts without automatic retries or text fallback.

- Add consent-gated remote configuration, scoped persistent cache, ETag refresh and strict typed getters.
- Fetch at session start, notify `on_config_ready`, and retain cached values offline.
- Attach experiment exposure labels when events enter the queue; discard stale identity responses and validate bounded public documents.
- Add four config regression cases and update session request-order checks.

## [0.3.0] - 2026-10-16

For games whose builds or source anyone can download. A game that sets a
key and none of the new options behaves as on 0.2.0, except for the
changes listed under Breaking.

### Breaking

* `Client` no longer throws `std::invalid_argument` on an empty
  `ingest_key`. The client is inert instead (see Added).
* A refused ingest key (`401`, or a `403` that is not the kill switch or a
  refused playtest token) on the settings check, the session, a batch,
  feedback or suggestions now ends the run: the queue is cleared, nothing
  is retried, `track()` returns false and `flush()` sends nothing. Before,
  events kept queueing and an explicit flush made one more attempt. A
  `401` on a batch still means an expired session: the client opens a new
  one first. `tracking_enabled()` is false after a refused key.
* Backoff waits carry plus or minus 20 percent jitter from the operating
  system's random source. `Retry-After` is still obeyed exactly. A bare
  `Queue` has no jitter unless `set_random_source` is called.
* Every event's data gains an `rs_event_id` member.
* An event whose data is over 8,192 bytes as JSON is dropped before it is
  queued: `track()` returns false, `stats().dropped` counts it,
  `stats().last_error` is `event_too_large` and one warning is logged for
  the run. Before, it was sent and refused by the server's 400.

### Added

* **Inert without a key.** An empty `ingest_key` makes no worker thread
  and no transport, writes no file, makes no request; every call is a
  quiet no-op. `Status::no_key` (code `no_key`), one warning silenced by
  `Config::optional`. `is_enabled()` is false.
* `Config::consent`: `Consent::opt_in` makes no device id and sends
  nothing, not even the settings check, before
  `set_tracking_enabled(true)`; the yes is saved in the state file as
  `opt_in=true`. `Consent::opt_out` stays the default. Events tracked
  before the yes are dropped; events right after it are queued while the
  settings check runs. Saying no again keeps the device id;
  `reset_device_id()` forgets it and returns an empty string.
* `Config::distribution`, sent on `POST /session` when set (trimmed, at
  most 40 UTF-16 units, no control characters; anything else is not sent
  and logs one warning).
* `rs_event_id` on every event: the first 16 characters of the device id,
  the start time in hex, an 8 hex character per-client nonce from the
  operating system's random source and a counter. It is part of the queued
  data, so a resend after a failure carries the same id.
* `Client::is_collecting()`, true only while the client is collecting.
* `limits::backoff_jitter`, `limits::max_event_bytes` and
  `Queue::set_random_source`.

### Typed events and performance sampling (included in this release)

### Added

* Typed event helpers `Client::track_purchase`, `track_resource`,
  `track_progression` and `track_error`. Each builds the reserved `rs_*`
  properties over `Client::track`, upper-cases the currency, cuts the error
  message to 200 characters and the stack to 2000, lets the reserved keys
  win over the caller's extra properties, and accepts an event name
  override. Nothing is validated or thrown; the server flags a bad event.
* Opt-in health sampling: `Config::performance` (default false) and
  `Client::sample_frame(double dt_seconds)`, called by the game once per
  frame. It samples once a second into a reservoir of at most 600, and
  `shutdown()` sends one `health` event with the median and 10th
  percentile frames per second, memory in megabytes and boot time in
  milliseconds where the platform exposes them (macOS and Linux). Nothing
  is sent when no sample was taken.
* The session request carries `"sdk": "cpp/<version>"`.

## [0.2.0] - 2026-10-10

Brings the C++ SDK to the shared Ravensight SDK contract. Pre-1.0, so this
minor version contains breaking changes.

### Breaking

* The device id is saved by default, in a per user directory named after
  the ingest key (`%APPDATA%\ravensight\<hash>`, `~/Library/Application
  Support/ravensight/<hash>`, or `$XDG_DATA_HOME` or `~/.local/share` then
  `ravensight/<hash>`). Before, without `device_id_file` every launch was a
  new player. Set `Config::storage_dir` where there is no `HOME` or
  `APPDATA`.
* `game_started` is queued when the client starts, or, for a client
  started disabled or opted out, when it is first enabled; never twice.
* A refused ingest key (`401`, or a `403` other than the special codes) now
  stops automatic sending for the run instead of retrying forever, and a
  settings `401` no longer assumes tracking is on.
* `Config::api_url` defaults to the bare host `https://api.ravensight.io`;
  a trailing `/api/v1` is stripped and appended again, so either form works.
* `Client::device_id()` returns `std::string` by value (it can change).
* Feedback with a category outside the six accepted ones, or a rating
  outside 1 to 5, is refused locally (`invalid_category`,
  `invalid_rating`) instead of being sent. Feedback while disabled reports
  the reason code (`disabled`, `tracking_disabled`, ...).
* `track()` sends a batch as soon as 50 events are queued, not only on the
  timer.

### Added

* `Client::set_tracking_enabled(bool)` and the free function
  `ravensight::set_tracking_enabled(config, bool)`: the player's opt-out,
  saved to `Config::state_file` at once and read at construction. A saved
  opt-out wins over `Config::enabled`.
* `Client::reset_device_id()`: a new saved id, the queue cleared and the
  session dropped.
* `Client::status()`, `ravensight::Status`, `ravensight::to_string` and
  `Config::on_status`, using the shared reason codes `disabled`,
  `invalid_key`, `tracking_disabled`, `offline`, `rate_limited`,
  `session_failed` and `playtest_job_closed`.
* The playtest path: `Config::playtest_token` and `playtest_run_id` (and
  job id and persona), the `RAVENSIGHT_PLAYTEST_*` environment variables,
  and `ravensight::apply_playtest_args` for the command line flags. A
  playtest run uses `pt-<run id>` in memory only, sends the bare token in
  `X-Ravensight-Playtest`, tags events as synthetic, and stops on
  `playtest_job_closed` or `invalid_playtest_token`. `Client::is_playtest()`.
* `Client::session_token()` and `Config::join_token`, sent once as
  `joinToken`, with a fallback to a plain session on `invalid_join_token`.
* `ravensight::feedback_categories`, `ravensight::generate_device_id`,
  `ravensight::default_storage_dir`, `Config::storage_dir`,
  `Config::state_file`, `Stats::last_error`, and `version.hpp`.
* Tests for every item above, driven through a fake transport.

### Fixed

* A client built with `enabled = false` sent `GET /settings` at start, and
  `fetch_suggestions` sent its request while the client was opted out or
  kill switched. Neither touches the network now.
* `403 tracking_disabled` from `POST /session` (or any endpoint) now stops
  the run like the settings kill switch, instead of retrying.
* Device ids take 16 bytes from the operating system's random source
  (`BCryptGenRandom`, `getentropy` or `/dev/urandom`) instead of one 32 bit
  seed.
* A `202` arriving after the queue was cleared and refilled no longer
  erases the new events: batches are acknowledged by sequence number.
* `503` honors `Retry-After`. A batch `401` re-opens the session at most
  twice in a row, then backs off.
* The final flush at shutdown holds the quit for at most about 1.5 seconds
  (the built in transport aborts a request in flight at that deadline).
* The README and example sent the invalid feedback category `balance`;
  they use `suggestion`.

## [0.1.0] - 2026-08-28

First public beta.

### Added

* `ravensight::Client`, the public API: a background worker thread that
  reads the server kill switch at boot, opens sessions, runs a 5 second
  flush timer and performs every network request off the game thread.
* `ravensight::Queue`, the complete protocol state machine with no network,
  thread or clock dependency: batching at the 50 event server limit, the
  offline queue with a 500 event drop oldest cap, re-authentication on 401,
  `Retry-After` on 429, exponential backoff from 10 seconds to 5 minutes,
  and oversize batch splitting on 400.
* `ravensight::Transport` seam with a built in `CurlTransport` over libcurl.
* A small internal JSON writer and tolerant reader, so the SDK has no third
  party JSON dependency.
* Feedback submission and EXPERIMENTAL agent suggestions.
* `game_started` and `game_exited` lifecycle events, a local privacy toggle,
  and an optional persisted device id.
* Unit tests for the JSON layer, the state machine and the client (driven
  through a fake transport), plus a GitHub Actions workflow that builds and
  runs them on ubuntu-latest with gcc and clang.

### Known limitations

* The shutdown flush is best effort and bounded by the request timeout; a
  process that exits without destroying the `Client` loses whatever is still
  queued, since the queue lives in memory only.
* Not yet shipped inside a released game. See the beta notice in the README.
