// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// The pure pieces of automatic error capture (scrub, template, caps, trail,
// crash records) and, on POSIX, the real terminate and signal hooks in a
// forked child process. No network.

#include <chrono>
#include <csignal>
#include <cstdio>
#include <exception>
#include <random>
#include <regex>
#include <thread>
#include <stdexcept>
#include <string>

#include "error_capture.hpp"
#include "ravensight/json.hpp"
#include "storage.hpp"
#include "temp_dirs.hpp"
#include "test_runner.hpp"

#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace ravensight::detail;

RS_TEST(scrub_matches_the_contract_rules) {
    const std::pair<std::string, std::string> cases[] = {
        {"mail bob.smith+x@example.co.uk now", "mail [email] now"},
        {"GET https://api.example.com/v1/a?token=abc&x=1#frag failed",
         "GET https://api.example.com/v1/a failed"},
        {"at https://user:secret@host.example/path", "at https://host.example/path"},
        {"Authorization: Bearer abc.def-123_456", "Authorization: [token]"},
        {"jwt eyJhbGciOi.eyJzdWIiOiIx.sig-_x end", "jwt [token] end"},
        {"key gt_live_ab12CD34 and gt_mcp_x", "key [token] and [token]"},
        {"at /Users/jacob/game/main.cpp:1", "at ~/game/main.cpp:1"},
        {"at /home/al/game/main.cpp", "at ~/game/main.cpp"},
        {"at C:\\Users\\Jo Ann\\x.cpp", "at ~\\x.cpp"},
        {"at C:/Users/jo/x.cpp", "at ~/x.cpp"},
        {"from 192.168.1.10 ok", "from [ip] ok"},
        {"from 2001:db8::1 and ::1 ok", "from [ip] and [ip] ok"},
        {"full fe80:0:0:0:0:0:0:1", "full [ip]"},
        {"hash 9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08", "hash [token]"},
        {"digits only 12345678901234567890123456789012", "digits only [token]"},
        {"b64 QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVo0NTY3ODk=", "b64 [token]"},
    };
    for (const auto& c : cases) {
        CHECK_EQ(scrub(c.first), c.second);
    }
}

RS_TEST(scrub_matches_every_shared_vector) {
    // tests/fixtures/scrub-vectors.json is copied from the platform repo's
    // docs/errors/scrub-vectors.json; the server and every SDK match it.
    std::string text;
    REQUIRE(read_text_file(std::string(RAVENSIGHT_TEST_FIXTURES) + "/scrub-vectors.json", text));
    const ravensight::json::Value vectors = ravensight::json::Value::parse(text);
    const ravensight::json::Value* cases = vectors.find("cases");
    double version = 0;
    vectors.get_number("version", version);
    CHECK_EQ(version, 8.0);
    REQUIRE(cases != nullptr && cases->size() == 132);
    for (std::size_t i = 0; i < cases->size(); ++i) {
        const auto& c = cases->at(i);
        const std::string out = scrub(c.get_string("in", ""));
        if (!CHECK_EQ(out, c.get_string("out", ""))) {
            std::printf("    case: %s\n", c.get_string("name", "").c_str());
        }
        // Idempotent: text the SDK scrubbed scrubs the same on the server.
        if (!CHECK_EQ(scrub(out), out)) {
            std::printf("    not idempotent: %s\n", c.get_string("name", "").c_str());
        }
    }
}

namespace {

// UTF-16 code units in UTF-8 text, the unit the vectors file counts in.
std::size_t utf16_units(const std::string& text) {
    std::size_t n = 0;
    for (const char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c & 0xC0) != 0x80) {
            n += c >= 0xF0 ? 2 : 1;
        }
    }
    return n;
}

} // namespace

RS_TEST(scrub_runs_every_shared_timing_case_in_bounded_time) {
    // Contract version 8: every rule is linear, so each 100,000 character
    // timing case scrubs inside its limit (Debug builds included).
    std::string text;
    REQUIRE(read_text_file(std::string(RAVENSIGHT_TEST_FIXTURES) + "/scrub-vectors.json", text));
    const ravensight::json::Value vectors = ravensight::json::Value::parse(text);
    const ravensight::json::Value* timing = vectors.find("timing");
    REQUIRE(timing != nullptr);
    const ravensight::json::Value* cases = timing->find("cases");
    double length = 0;
    double max_ms = 0;
    timing->get_number("length", length);
    timing->get_number("max_ms", max_ms);
    REQUIRE(cases != nullptr && cases->size() == 51 && length > 0 && max_ms > 0);
    for (std::size_t i = 0; i < cases->size(); ++i) {
        const auto& c = cases->at(i);
        const std::string unit = c.get_string("repeat", "");
        const std::size_t units = utf16_units(unit);
        REQUIRE(units > 0);
        const std::size_t count = (static_cast<std::size_t>(length) + units - 1) / units;
        std::string input = c.get_string("prefix", "");
        input.reserve(input.size() + unit.size() * count + 16);
        for (std::size_t k = 0; k < count; ++k) {
            input += unit;
        }
        input += c.get_string("suffix", "");
        const auto started = std::chrono::steady_clock::now();
        const std::string out = scrub(input);
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - started)
                              .count();
        if (!CHECK(ms < max_ms)) {
            std::printf("    timing %s took %.0f ms\n", c.get_string("name", "").c_str(), ms);
        }
        (void)out;
    }
    // The URL rule is a scan, not a regex: a long word that ends in "://"
    // (one start per word) and a long query stay linear too.
    for (const std::string unit : {"a.", "a1", "\xC3\xA9", "_"}) {
        std::string input;
        while (input.size() < 200000) {
            input += unit;
        }
        input += "://h/x?" + std::string(100000, '(');
        const auto started = std::chrono::steady_clock::now();
        const std::string out = scrub(input);
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - started)
                              .count();
        CHECK(ms < max_ms);
        CHECK(out.size() < input.size());
    }
}

RS_TEST(scrub_hand_scans_match_the_reference_at_the_edges) {
    // Contract version 8: every rule is a linear scan; these are the edges
    // the regular expressions they replaced had.
    CHECK_EQ(scrub("dir C:\\Users\\"), std::string("dir ~"));
    CHECK_EQ(scrub("C:/Users/"), std::string("~"));
    CHECK_EQ(scrub("ip dead:beef:cafe:face:dead:beef:cafe:face end"), std::string("ip [ip] end"));
    CHECK_EQ(scrub("call Face::Add failed"), std::string("call Face::Add failed"));
    CHECK_EQ(scrub("x1.2.3.4 1.2.3.4x 1.2.3.4"), std::string("x1.2.3.4 1.2.3.4x [ip]"));
    CHECK_EQ(scrub("key gt_ gt_a xgt_b"), std::string("key gt_ [token] xgt_b"));
    CHECK_EQ(scrub("at /home/bob smith:3 /Home/x"), std::string("at ~:3 /Home/x"));
}

RS_TEST(scrub_catches_secrets_with_slashes) {
    CHECK_EQ(scrub("aws wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY1 leaked"),
             std::string("aws [token] leaked"));
    CHECK_EQ(scrub("blob QmFzZTY0/ZW5jb2RlZA2ZGF0YQ8+cGFkZGluZ3Rlc3Q= end"),
             std::string("blob [token] end"));
}

RS_TEST(scrub_v7_needs_words_or_path_evidence) {
    // Contract version 7: a digit-free name stays only in a call or member
    // place, and a slashed run needs path evidence to stay a path.
    // A word-shaped name outside a call or member place is a token.
    CHECK_EQ(scrub("OnPointerClickHandlerImplementationForTheMenu failed"),
             std::string("[token] failed"));
    // Every part is under 32 characters, CamelCase too, even in a member place.
    CHECK_EQ(scrub("at Menu.OnPointerClickHandlerImplementationForTheMenu"),
             std::string("at Menu.[token]"));
    CHECK_EQ(scrub("at menu.on_pointer_click_handler_for_the_main_menu_screen"),
             std::string("at menu.on_pointer_click_handler_for_the_main_menu_screen"));
    // A real extension is 1 to 6 letters or digits; all caps with a digit is
    // at most 3 characters.
    CHECK_EQ(scrub("at src/levels/world/chapter/boss_fight/arena_spawner.cppsource now"),
             std::string("at [token].cppsource now"));
    CHECK_EQ(scrub("at /Game/UE5/X86/Arena_Night_Variant_Two/AB12"), std::string("at [token]"));
    CHECK_EQ(scrub("cfg ab12cd/ef34gh/ij56kl/mn78op/qr90st/uv12wx"), std::string("cfg [token]"));
    CHECK_EQ(scrub("at /Game/Maps/Level2/Sublevels/Arena_Night_Variant_Two"),
             std::string("at /Game/Maps/Level2/Sublevels/Arena_Night_Variant_Two"));
    CHECK_EQ(scrub("at _on_inventory_slot_gui_input_received_now (slot.cpp:3)"),
             std::string("at _on_inventory_slot_gui_input_received_now (slot.cpp:3)"));
}

RS_TEST(scrub_leaves_code_and_paths_alone) {
    const std::string untouched[] = {
        "OnPointerClick_HandlerImplementation_ForTheMenu() failed",
        "at on_pointer_click_handler_for_the_menu (menu.cpp:4)",
        // The digit rule needs a digit in the RUN, and '/' ends a run, so a
        // long asset path with digits in it survives.
        "a deep asset path assets/sprites/player_01/idle_animation/frame_02.png",
        "/opt/build/game_2/src/gameplay/level_loader_v2/streaming_chunk_09.cpp:120",
        "cpp Foo::Bar at 12:30:45",
        "ravensight::detail::scrub(std::string const&)",
        "abc::def failed",
    };
    for (const auto& text : untouched) {
        CHECK_EQ(scrub(text), text);
    }
    CHECK_EQ(scrub(""), std::string(""));
}

RS_TEST(scrub_field_is_fast_on_one_huge_word_shaped_run) {
    // The long-run checks on one run the size of the 4x cut stay linear.
    for (const std::string unit : {"Ab", "Abc1", "a", "Ab_", "ab1/", "/Ab", "a1b2", "@"}) {
        std::string huge;
        if (unit == "@") {
            huge = std::string(7990, 'a') + " @"; // a long run, then an '@'
        }
        while (huge.size() < 200000) {
            huge += unit;
        }
        const auto started = std::chrono::steady_clock::now();
        const std::string out = scrub_field(huge + "()", error_stack_chars);
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        CHECK(seconds < 1.0);
        CHECK(out.size() <= error_stack_chars);
    }
}

RS_TEST(email_scan_matches_the_regex_on_random_text) {
    // The email rule is a hand-written linear scan; it must replace exactly
    // what the server's (?<![A-Za-z0-9._%+-])[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+
    // \.[A-Za-z]{2,} replaces. std::regex has no lookbehind, so the reference
    // here captures the character before instead (it is never part of an
    // address, so the matches are the same). The alphabet and length (under
    // 32, no digits, no ':' or '/') reach no other scrub rule except the
    // glued email pass (contract version 8), which fires only where an
    // [email] is followed by a local part character: those texts are skipped.
    const std::regex email(R"((^|[^A-Za-z0-9._%+-])[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,})");
    const std::regex glued(R"(\[email\][A-Za-z0-9._%+-])");
    int compared = 0;
    const std::string alphabet = "ab.@-_%+ Z";
    std::mt19937 rng(7);
    for (int n = 0; n < 20000; ++n) {
        std::string text;
        const std::size_t len = rng() % 30;
        for (std::size_t k = 0; k < len; ++k) {
            text.push_back(alphabet[rng() % alphabet.size()]);
        }
        const std::string want = std::regex_replace(text, email, "$1[email]");
        if (std::regex_search(want, glued)) {
            continue;
        }
        ++compared;
        if (!CHECK_EQ(scrub(text), want)) {
            std::printf("    input: %s\n", text.c_str());
            break;
        }
    }
    CHECK(compared > 15000);
    // Version 7 starts no address right after a match; the glued pass then
    // takes one that follows an [email] directly.
    CHECK_EQ(scrub("a@b.com_c@d.com@secret-host.org x"), std::string("[email]_c@[email] x"));
    CHECK_EQ(scrub("a@b.com+c@d.com end"), std::string("[email][email] end"));
}

RS_TEST(scrub_is_idempotent) {
    const std::string once =
        scrub("bob@x.io at https://h.io/a?b=1 from 10.0.0.1 gt_pub_abc Bearer t /home/me/x");
    CHECK_EQ(scrub(once), once);
}

RS_TEST(scrub_field_cuts_before_and_after_so_huge_input_is_fast) {
    std::string huge;
    while (huge.size() < 200000) {
        huge += "user a@b.io at /home/me/x 10.0.0.1 Face::Add abc123def456ghi789jkl012mno345pqr678 ";
    }
    huge.resize(200000);
    const auto started = std::chrono::steady_clock::now();
    const std::string out = scrub_field(huge, error_message_chars);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    CHECK(seconds < 1.0);
    CHECK(out.size() <= error_message_chars);
    CHECK(out.find("a@b.io") == std::string::npos);
    CHECK(out.find("Face::Add") != std::string::npos);
}

RS_TEST(message_template_replaces_variable_parts) {
    CHECK_EQ(message_template("player 42 hit 3.5 damage"), std::string("player <n> hit <n> damage"));
    CHECK_EQ(message_template("missing 'sword_1' in deadbeef12"),
             std::string("missing <str> in <hex>"));
    CHECK_EQ(message_template("id 123e4567-e89b-12d3-a456-426614174000"), std::string("id <uuid>"));
    CHECK_EQ(message_template("load https://x.io/a/1 failed"), std::string("load <url> failed"));
}

RS_TEST(cut_chars_counts_code_points) {
    CHECK_EQ(cut_chars("h\xC3\xA9llo", 2), std::string("h\xC3\xA9"));
    CHECK_EQ(cut_chars("abc", 10), std::string("abc"));
}

RS_TEST(limiter_caps_per_key_per_minute_and_per_run) {
    CaptureLimiter limiter;
    double t = 1000.0;
    // Three per key.
    CHECK(limiter.allow("a", t));
    CHECK(limiter.allow("a", t));
    CHECK(limiter.allow("a", t));
    CHECK(!limiter.allow("a", t));
    // Six a minute: three more spend the bucket.
    CHECK(limiter.allow("b", t));
    CHECK(limiter.allow("c", t));
    CHECK(limiter.allow("d", t));
    CHECK(!limiter.allow("e", t));
    // Ten seconds refill one token.
    CHECK(limiter.allow("e", t + 10.0));
    CHECK(!limiter.allow("f", t + 10.0));
    CHECK_EQ(limiter.captured(), 7);
    // has_room looks at the run cap and the bucket without counting.
    CHECK(!limiter.has_room(t + 10.0));
    CHECK(limiter.has_room(t + 20.0));
    CHECK(limiter.has_room(t + 20.0));
    CHECK_EQ(limiter.captured(), 7);

    // Thirty a run, however slowly they come.
    CaptureLimiter slow;
    int allowed = 0;
    for (int i = 0; i < 100; ++i) {
        if (slow.allow("k" + std::to_string(i), 60.0 * i)) {
            ++allowed;
        }
    }
    CHECK_EQ(allowed, captures_per_run);
    CHECK(!slow.has_room(1e9));

    // Ten trails.
    int trails = 0;
    while (slow.take_trail()) {
        ++trails;
    }
    CHECK_EQ(trails, trails_per_run);
    slow.reset();
    CHECK(slow.take_trail());
    CHECK_EQ(slow.captured(), 0);
}

RS_TEST(trail_keeps_twenty_scrubbed_lines_in_order) {
    Trail trail;
    for (int i = 0; i < 25; ++i) {
        trail.add(i * 10, "info", "line " + std::to_string(i));
    }
    CHECK_EQ(trail.size(), static_cast<std::size_t>(20));
    const std::string text = trail.text();
    CHECK_EQ(text.substr(0, text.find('\n')), std::string("+50 info line 5"));
    CHECK(text.find("+240 info line 24") != std::string::npos);

    Trail one;
    one.add(5, "error", "mail a@b.io\nnow");
    CHECK_EQ(one.text(), std::string("+5 error mail [email] now"));
    one.add(-3, "info", "   ");
    CHECK_EQ(one.size(), static_cast<std::size_t>(1));
}

RS_TEST(trail_lines_and_total_are_cut) {
    Trail trail;
    for (int i = 0; i < 20; ++i) {
        // Words, not one long run: a run of 32 or more letters is a token.
        std::string line;
        for (int k = 0; k < 150; ++k) {
            line += "x ";
        }
        trail.add(1, "info", line);
    }
    const std::string text = trail.text();
    CHECK(text.size() <= trail_chars);
    CHECK_EQ(text.substr(0, text.find('\n')).size(), trail_line_chars);
}

RS_TEST(crash_records_round_trip) {
    CrashRecord record;
    record.type = "std::runtime_error";
    record.message = "save \"slot\" failed";
    record.timestamp = 1700000000;
    CrashRecord back;
    REQUIRE(parse_crash(serialize_crash(record), back));
    CHECK_EQ(back.type, record.type);
    CHECK_EQ(back.message, record.message);
    CHECK_EQ(back.timestamp, record.timestamp);
    CHECK(!parse_crash("not json", back));

    CrashRecord sig;
    REQUIRE(parse_signal_record("signal 11 1700000001\n", sig));
    CHECK_EQ(sig.type, std::string("SIGSEGV"));
    CHECK_EQ(sig.message, std::string("Fatal signal SIGSEGV"));
    CHECK_EQ(sig.timestamp, 1700000001LL);
    CHECK(!parse_signal_record("garbage", sig));
}

RS_TEST(describe_current_exception_reads_type_and_what) {
    try {
        throw std::out_of_range("index 7 past the end");
    } catch (...) {
        const CrashRecord record = describe_current_exception();
        CHECK_EQ(record.type, std::string("std::out_of_range"));
        CHECK_EQ(record.message, std::string("index 7 past the end"));
    }
    try {
        throw 42;
    } catch (...) {
        const CrashRecord record = describe_current_exception();
        CHECK_EQ(record.type, std::string("unknown"));
        CHECK_EQ(record.message, std::string("uncaught exception of type unknown"));
    }
    const CrashRecord none = describe_current_exception();
    CHECK_EQ(none.type, std::string("std::terminate"));
}

#if !defined(_WIN32)

namespace {

void throw_uncaught() noexcept(false) {
    throw std::runtime_error("save failed for /Users/jacob/slot1.sav");
}

/// Forks, runs body in the child (which must die), returns the wait status.
template <typename Body>
int in_child(Body body) {
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        body();
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return status;
}

} // namespace

RS_TEST(terminate_handler_records_the_exception_and_chains) {
    const std::string dir = rstest::make_temp_dir();
    const std::string path = join_path(dir, "crash");
    const std::string signal_path = join_path(dir, "crash_signal");
    const int status = in_child([&] {
        install_terminate_handler(path);
        install_signal_handlers(signal_path);
        std::thread([] { throw_uncaught(); }).join();
    });
    // The previous handler (the default, std::abort) still ran.
    CHECK(WIFSIGNALED(status));
    CHECK_EQ(WTERMSIG(status), SIGABRT);
    std::string text;
    REQUIRE(read_text_file(path, text));
    struct stat info;
    REQUIRE(stat(path.c_str(), &info) == 0);
    CHECK_EQ(info.st_mode & 0777, static_cast<mode_t>(0600));
    CrashRecord record;
    REQUIRE(parse_crash(text, record));
    CHECK_EQ(record.type, std::string("std::runtime_error"));
    // Scrubbed before it reached the disk.
    CHECK_EQ(record.message, std::string("save failed for ~/slot1.sav"));
    CHECK(record.timestamp > 0);
    // The SIGABRT that followed did not write a second record.
    CHECK(!read_text_file(signal_path, text));
}

RS_TEST(terminate_handler_installs_once_and_uninstalls) {
    const std::string dir = rstest::make_temp_dir();
    const std::terminate_handler before = std::get_terminate();
    CHECK(install_terminate_handler(join_path(dir, "crash")));
    CHECK(install_terminate_handler(join_path(dir, "crash")));
    CHECK(terminate_handler_installed());
    uninstall_terminate_handler();
    CHECK(!terminate_handler_installed());
    CHECK(std::get_terminate() == before);
}

RS_TEST(signal_handler_writes_a_record_then_dies_as_before) {
    const std::string dir = rstest::make_temp_dir();
    const std::string path = join_path(dir, "crash_signal");
    const int status = in_child([&] {
        install_signal_handlers(path);
        std::raise(SIGSEGV);
    });
    CHECK(WIFSIGNALED(status));
    CHECK_EQ(WTERMSIG(status), SIGSEGV);
    std::string text;
    REQUIRE(read_text_file(path, text));
    CrashRecord record;
    REQUIRE(parse_signal_record(text, record));
    CHECK_EQ(record.type, std::string("SIGSEGV"));
}

namespace {
void game_own_handler(int) { _exit(42); }
volatile std::sig_atomic_t g_runtime_handled = 0;
void runtime_handler(int) { g_runtime_handled = 1; } // handles it and returns
} // namespace

RS_TEST(signal_handler_chains_to_the_game_handler_and_writes_nothing) {
    const std::string dir = rstest::make_temp_dir();
    const std::string path = join_path(dir, "crash_signal");
    const int status = in_child([&] {
        std::signal(SIGFPE, &game_own_handler);
        install_signal_handlers(path);
        std::raise(SIGFPE);
    });
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 42);
    // The game's handler decided; the SDK did not call it a crash.
    std::string text;
    CHECK(!read_text_file(path, text));
}

RS_TEST(a_signal_a_managed_runtime_handles_is_not_a_crash) {
    const std::string dir = rstest::make_temp_dir();
    const std::string path = join_path(dir, "crash_signal");
    const int status = in_child([&] {
        std::signal(SIGSEGV, &runtime_handler);
        install_signal_handlers(path);
        std::raise(SIGSEGV); // the runtime handles it and the game goes on
        _exit(g_runtime_handled ? 7 : 1);
    });
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 7);
    std::string text;
    CHECK(!read_text_file(path, text));
}

RS_TEST(signal_handlers_run_on_an_alternate_stack) {
    const std::string dir = rstest::make_temp_dir();
    const int status = in_child([&] {
        install_signal_handlers(join_path(dir, "crash_signal"));
        struct sigaction current;
        sigaction(SIGSEGV, nullptr, &current);
        stack_t stack;
        sigaltstack(nullptr, &stack);
        _exit((current.sa_flags & SA_ONSTACK) != 0 && (stack.ss_flags & SS_DISABLE) == 0 ? 0 : 1);
    });
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 0);
}

#endif
