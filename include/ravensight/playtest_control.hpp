// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// The playtest pause hook: lets the Ravensight playtest runner freeze, slow
// down or step the game's clock between the playtester's decisions.
//
// Plain C++ has no engine clock to stop, so this class does not pause
// anything by itself. It answers the runner and hands the game a scale to run
// at (time_scale(): 0 paused, 0 < s <= 1 slowed or normal). A game that
// registers a handler with set_time_handler() says so in its hello and the
// runner pauses it between decisions; a game that does not register one is
// not paused, and the runner plays it in real time exactly as before.
//
// Off unless the runner launched the game: it starts only when
// RAVENSIGHT_PLAYTEST_CONTROL, RAVENSIGHT_PLAYTEST_TOKEN and
// RAVENSIGHT_PLAYTEST_RUN_ID are all set (checked once, at construction) on
// Windows, macOS or Linux. It needs no ingest key and sends nothing to the
// Ravensight API. Contract: docs/playtest/PAUSE_HOOK_CONTRACT.md in the
// platform repository.

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ravensight {

struct PlaytestControlOptions {
    /// Set to false to switch the hook off even during a playtest run.
    bool playtest_control = true;
    /// Shown in the hello as the engine, for the run's report (for example
    /// "my engine 2.1"). Never sent anywhere else.
    std::string engine = "C++";
};

/// The tracked player body in a View3d.
struct View3dPlayer {
    /// Its object name (control characters are dropped, cut to 64
    /// characters; empty is sent as "player").
    std::string name;
    std::array<double, 3> position{};
    /// Metres per second.
    std::array<double, 3> velocity{};
    /// It stands on a floor.
    bool grounded = false;
    /// A wall blocked it since the previous read (false when you cannot tell).
    bool against_wall = false;
};

/// The axis aligned bounds of the level's static solid geometry.
struct View3dWorld {
    std::array<double, 3> min{};
    std::array<double, 3> max{};
};

/// The game's 3D view for the playtest runner's 3D checks (contract section
/// 9). Metres, Y up, the engine's own handedness. Read only by the local
/// runner that launched the game; nothing is sent to Ravensight.
struct View3d {
    /// The camera the player sees through.
    std::array<double, 3> camera_position{};
    /// Directions of that camera; any length above 0.000001 (sent as unit).
    std::array<double, 3> camera_forward{};
    std::array<double, 3> camera_up{};
    /// Solid geometry within the camera's near plane distance, not counting
    /// the player or what the camera rides on.
    bool obstructed = false;
    /// What is in the way, when obstructed (optional).
    std::string obstructed_by;
    /// Empty when the game tracks no player body.
    std::optional<View3dPlayer> player;
    /// Empty when the level's bounds are not known.
    std::optional<View3dWorld> world;
    /// The game's own pause (a pause menu), never the pause the runner holds.
    bool game_paused = false;
};

/// One rendered frame for the playtest runner (contract section 11): the
/// whole drawable area of the game's window at its pixel size, as the player
/// sees it, encoded as PNG. Read only by the local runner that launched the
/// game; nothing is sent to Ravensight.
struct Frame {
    /// The PNG's own size in pixels, 1 to 16384 each.
    int width = 0;
    int height = 0;
    /// The PNG file's bytes, 1 to 16,777,216 of them.
    std::vector<std::uint8_t> png;
};

/// Hands a frame back to the SDK later (std::nullopt for none). Call it once,
/// on the thread that calls tick(); later calls, and a call after the
/// 2,000 ms capture guard has run out, are ignored.
using FrameCallback = std::function<void(std::optional<Frame>)>;

class PlaytestControl {
public:
    /// Checks the environment once. Not active: every method is a no-op and
    /// time_scale() is always 1.
    explicit PlaytestControl(const PlaytestControlOptions& options = {});
    ~PlaytestControl();
    PlaytestControl(const PlaytestControl&) = delete;
    PlaytestControl& operator=(const PlaytestControl&) = delete;

    /// The game's handler: called with the scale to run at (0 paused) each
    /// time it changes; return true once applied, false to refuse. A refusal
    /// keeps the state only for the runner's own requests: a pause that
    /// times out or a runner that goes away resumes the game whatever the
    /// handler returns (it is called once with the running scale). Register
    /// it right after construction, before the first tick(): the hello is
    /// sent on the first tick that connects, and only a game with a handler
    /// says it can be paused. unscaled_time_stops: true when nothing driven
    /// by real time moves while the game is paused.
    void set_time_handler(std::function<bool(double)> handler, bool unscaled_time_stops = false);

    /// Opt in to the runner's 3D checks: the provider returns the current
    /// view, or std::nullopt when there is none right now (no camera, a
    /// loading screen). Called on the game thread from tick(), only when the
    /// runner asks for the view; a provider that throws answers no view.
    /// Register it before the first tick() (with a time handler: a game the
    /// runner cannot pause offers no view). An empty function switches the
    /// view off.
    void set_view_provider(std::function<std::optional<View3d>()> provider);

    /// Opt in to game frames: the runner sees the game through PNGs the game
    /// takes itself, with no screen capture permission. The provider returns
    /// the frame now, or std::nullopt when there is none; a provider that
    /// throws answers no frame. Called on the game thread from tick(), only
    /// when the runner asks for a frame. Register it before the first tick()
    /// (with a time handler: a game the runner cannot pause offers no
    /// frames). An empty function switches frames off. Replaces a deferred
    /// provider.
    void set_frame_provider(std::function<std::optional<Frame>()> provider);

    /// The same, for a game that can only read its frame later in its frame
    /// loop (after drawing): the provider is called from tick() with a
    /// callback, and the game calls that callback once, on the game thread,
    /// with the PNG (or std::nullopt) when it has it. The runner's answer
    /// goes out on the next tick() after the callback, or with no frame when
    /// 2,000 ms of real time (as passed to tick()) go by without one. Calling
    /// the callback inside the provider answers at once. Replaces an
    /// immediate provider; an empty function switches frames off.
    void set_deferred_frame_provider(std::function<void(FrameCallback)> provider);

    /// Call once a frame on the game thread with the real milliseconds since
    /// the last frame. scaled_ms is the game time the frame ran, when the
    /// game knows it; by default real_ms times time_scale(). Never blocks.
    void tick(double real_ms, double scaled_ms = -1.0);

    /// The scale the game should run at this frame: 0 paused, else the
    /// running scale (1 unless the runner asked for slow motion).
    double time_scale() const;

    /// True when the environment turned the hook on for this launch.
    bool active() const;
    /// True once both sides proved they hold the launch's secret.
    bool authenticated() const;
    /// True once the channel ended for good (the game runs at its own scale).
    bool closed() const;

    /// Ends the channel and gives the game its own clock back.
    void close();

    /// Exposed for tests and engines that read their own environment.
    /// Whether the variables in env (and the platform) turn the hook on.
    static bool should_activate(const std::function<std::string(const char*)>& env,
                                const std::string& platform, bool switched_off);
    /// "desktop" on Windows, macOS and Linux, else "other".
    static const char* platform();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ravensight
