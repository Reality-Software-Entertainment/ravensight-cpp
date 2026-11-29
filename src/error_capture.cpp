// Copyright 2026 Reality Software Entertainment. MIT licensed.

#include "error_capture.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <mutex>
#include <regex>
#include <typeinfo>

#include "ravensight/json.hpp"
#include "storage.hpp"

#if defined(__GNUG__) || defined(__clang__)
#include <cxxabi.h>
#endif

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#define RAVENSIGHT_POSIX_SIGNALS 1
#endif

namespace ravensight {
namespace detail {

std::string cut_chars(const std::string& text, std::size_t max_chars) {
    std::size_t chars = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
            if (chars == max_chars) {
                return text.substr(0, i);
            }
            ++chars;
        }
    }
    return text;
}

// --- Scrub --------------------------------------------------------------------

namespace {

using std::regex;
using std::regex_constants::ECMAScript;
using std::regex_constants::icase;

bool is_space_byte(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/// A byte of the word before "://" (contract version 8): an ASCII letter or
/// digit, '_', '+', '.', '-', or any byte of a character outside ASCII.
bool is_scheme_byte(char ch) {
    const auto c = static_cast<unsigned char>(ch);
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '+' || c == '.' || c == '-' || c >= 0x80;
}

/// 1. scheme://[userinfo@]host/path[?query][#fragment] keeps scheme, host
/// and path. The scheme is the whole word before "://", from a word boundary
/// where every character outside ASCII is a word character (contract
/// version 8), so 1.https://, x_https:// and a scheme joined to a letter
/// outside ASCII are URLs too. Userinfo goes up to the LAST '@' before the
/// path; the query and fragment run to a space, quote, '<' or '>' (a '(' does
/// not end them). Hand written and linear: one start per word.
std::string replace_urls(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (!is_scheme_byte(s[i]) || (i > 0 && is_scheme_byte(s[i - 1]))) {
            out.push_back(s[i++]);
            continue;
        }
        std::size_t j = i;
        while (j < s.size() && is_scheme_byte(s[j])) {
            ++j;
        }
        if (s.compare(j, 3, "://") != 0) {
            out.append(s, i, j - i); // every start inside this word stops here too
            i = j;
            continue;
        }
        j += 3;
        out.append(s, i, j - i);
        std::size_t k = j;
        std::size_t last_at = std::string::npos;
        for (; k < s.size(); ++k) {
            const char c = s[k];
            if (is_space_byte(c) || c == '/' || c == '?' || c == '#' || c == '\'' || c == '"' || c == '<' ||
                c == '>') {
                break;
            }
            if (c == '@') {
                last_at = k;
            }
        }
        if (last_at != std::string::npos) {
            j = last_at + 1; // drop user:password@
        }
        std::size_t p = j;
        while (p < s.size() && !is_space_byte(s[p]) && s[p] != '?' && s[p] != '#' && s[p] != '\'' &&
               s[p] != '"' && s[p] != '<' && s[p] != '>') {
            ++p;
        }
        out.append(s, j, p - j);
        if (p < s.size() && (s[p] == '?' || s[p] == '#')) {
            while (p < s.size() && !is_space_byte(s[p]) && s[p] != '\'' && s[p] != '"' && s[p] != '<' &&
                   s[p] != '>') {
                ++p;
            }
        }
        i = p;
    }
    return out;
}

/// Replaces every match of re with what fn returns for it.
template <typename Fn>
std::string replace_each(const std::string& text, const regex& re, Fn fn) {
    std::string out;
    std::size_t last = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), re); it != std::sregex_iterator();
         ++it) {
        const std::smatch& match = *it;
        const auto position = static_cast<std::size_t>(match.position(0));
        out.append(text, last, position - last);
        out += fn(match);
        last = position + static_cast<std::size_t>(match.length(0));
    }
    out.append(text, last, std::string::npos);
    return out;
}

bool has_digit(const std::string& text) {
    return std::any_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool in_token_class(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' ||
           c == '/' || c == '=' || c == '_' || c == '-';
}

bool is_alnum(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool is_upper(char c) {
    return c >= 'A' && c <= 'Z';
}

bool is_lower_digit(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

// Contract version 7, ported from the server's rule 6 (src/services/
// errorScrub.js). A word part is under 32 characters and lower case
// (inventory), CamelCase (InventorySlot2) or an acronym of 1 to 6 capitals
// or digits (UI, UE5). Its digits are one run of at most 4 at its end (so
// abc123def456 is not a word), and an all caps part with both a capital and
// a digit is at most 3 characters (UE5 and X86 are words, AB12 is not).
// Hand written, not std::regex: linear, and no recursion per character.
bool is_word_part(const std::string& p) {
    if (p.empty() || p.size() >= 32) {
        return false;
    }
    // ^[^0-9]*[0-9]{0,4}$
    std::size_t digits = 0;
    while (digits < p.size() && p[p.size() - 1 - digits] >= '0' && p[p.size() - 1 - digits] <= '9') {
        ++digits;
    }
    if (digits > 4 || has_digit(p.substr(0, p.size() - digits))) {
        return false;
    }
    // ^[A-Z0-9]{1,6}$: with a capital and a digit, at most 3 characters,
    // whichever other shape it also matches.
    if (p.size() <= 6) {
        bool caps = true;
        bool has_upper = false;
        for (char c : p) {
            if (is_upper(c)) {
                has_upper = true;
            } else if (!(c >= '0' && c <= '9')) {
                caps = false;
                break;
            }
        }
        if (caps) {
            return !(has_upper && digits > 0 && p.size() > 3);
        }
    }
    // ^[a-z0-9]+$
    bool lower = true;
    for (char c : p) {
        if (!is_lower_digit(c)) {
            lower = false;
            break;
        }
    }
    if (lower) {
        return true;
    }
    // ^[A-Z][a-z0-9]*(?:[A-Z][a-z0-9]+)*$
    if (!is_upper(p[0])) {
        return false;
    }
    std::size_t i = 1;
    while (i < p.size() && is_lower_digit(p[i])) {
        ++i;
    }
    while (i < p.size()) {
        if (!is_upper(p[i])) {
            return false;
        }
        const std::size_t hump = ++i;
        while (i < p.size() && is_lower_digit(p[i])) {
            ++i;
        }
        if (i == hump) {
            return false;
        }
    }
    return true;
}

/// Made of words: split on '_' or '-', every part empty or a word part. A
/// path piece (`allow_empty` false) has no empty part: no doubled, leading
/// or trailing separator, as in version 6.
bool is_words(const std::string& text, std::size_t begin, std::size_t end, bool allow_empty = true) {
    std::size_t start = begin;
    for (std::size_t i = begin; i <= end; ++i) {
        if (i < end && text[i] != '_' && text[i] != '-') {
            continue;
        }
        if (i == start) {
            if (!allow_empty) {
                return false;
            }
        } else if (!is_word_part(text.substr(start, i - start))) {
            return false;
        }
        start = i + 1;
    }
    return true;
}

/// A combining mark (U+0300-036F, U+1AB0-1AFF, U+1DC0-1DFF, U+20D0-20FF,
/// U+FE20-FE2F) decoded from the UTF-8 at `at`. All are 2 or 3 bytes.
bool is_combining_mark_at(const std::string& text, std::size_t at) {
    if (at >= text.size()) {
        return false;
    }
    const auto b = [&](std::size_t k) { return static_cast<unsigned char>(text[k]); };
    unsigned cp = 0;
    if ((b(at) & 0xE0) == 0xC0 && at + 1 < text.size() && (b(at + 1) & 0xC0) == 0x80) {
        cp = ((b(at) & 0x1Fu) << 6) | (b(at + 1) & 0x3Fu);
    } else if ((b(at) & 0xF0) == 0xE0 && at + 2 < text.size() && (b(at + 1) & 0xC0) == 0x80 &&
               (b(at + 2) & 0xC0) == 0x80) {
        cp = ((b(at) & 0x0Fu) << 12) | ((b(at + 1) & 0x3Fu) << 6) | (b(at + 2) & 0x3Fu);
    } else {
        return false;
    }
    return (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
           (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
           (cp >= 0xFE20 && cp <= 0xFE2F);
}

/// A '(' at `at` that opens a call: a combining mark right after it fails
/// closed, so it is not a call.
bool is_call_at(const std::string& text, std::size_t at) {
    return at < text.size() && text[at] == '(' && !is_combining_mark_at(text, at + 1);
}

/// A name: no digit, no '/', made of words, where code names sit: followed
/// by '(' or ' (' (a call or a stack frame), or right after '.' or '::'.
bool is_name(const std::string& text, std::size_t begin, std::size_t end) {
    for (std::size_t i = begin; i < end; ++i) {
        if ((text[i] >= '0' && text[i] <= '9') || text[i] == '/') {
            return false;
        }
    }
    if (!is_words(text, begin, end)) {
        return false;
    }
    const bool call =
        is_call_at(text, end) || (end < text.size() && text[end] == ' ' && is_call_at(text, end + 1));
    const bool member = (begin >= 1 && text[begin - 1] == '.') ||
                        (begin >= 2 && text[begin - 2] == ':' && text[begin - 1] == ':');
    return call || member;
}

/// A path: a '/', every '/' piece empty or under 32 characters and made of
/// words, and evidence: it starts with '/', or a real extension follows it
/// ('.', 1 to 6 letters or digits, then the end or a character outside the
/// run alphabet, so .a1b2c3d4e5 and .gd_<secret> are not extensions).
bool is_path(const std::string& text, std::size_t begin, std::size_t end) {
    bool slash = false;
    for (std::size_t i = begin; i < end; ++i) {
        slash = slash || text[i] == '/';
    }
    if (!slash) {
        return false;
    }
    bool extension = false;
    if (end < text.size() && text[end] == '.') {
        std::size_t m = 0;
        while (end + 1 + m < text.size() && is_alnum(text[end + 1 + m])) {
            ++m;
        }
        const std::size_t after = end + 1 + m;
        extension = m >= 1 && m <= 6 && (after >= text.size() || !in_token_class(text[after]));
    }
    if (text[begin] != '/' && !extension) {
        return false;
    }
    std::size_t start = begin;
    for (std::size_t i = begin; i <= end; ++i) {
        if (i < end && text[i] != '/') {
            continue;
        }
        if (i > start && (i - start >= 32 || !is_words(text, start, i, false))) {
            return false;
        }
        start = i + 1;
    }
    return true;
}

/// 6. Runs of 32 or more [A-Za-z0-9+/=_-] become [token] unless the run is
/// a name or a path. So a secret is caught with or without a digit or a
/// '/', and res://addons/inventory_system2/... survives.
std::string scrub_long_runs(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        if (!in_token_class(text[i])) {
            out.push_back(text[i++]);
            continue;
        }
        std::size_t end = i;
        while (end < text.size() && in_token_class(text[end])) {
            ++end;
        }
        if (end - i >= 32 && !is_name(text, i, end) && !is_path(text, i, end)) {
            out += "[token]";
        } else {
            out.append(text, i, end - i);
        }
        i = end;
    }
    return out;
}

} // namespace

namespace {

bool is_email_local(char c) {
    return is_alnum(c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-';
}

bool is_alpha(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/// The email rule, [A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}, as a
/// linear scan with the same leftmost, greedy matches as std::regex_replace
/// (which rescans a long run from every position: quadratic).
std::string replace_emails(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        if (!is_email_local(text[i])) {
            out.push_back(text[i++]);
            continue;
        }
        std::size_t j = i;
        while (j < text.size() && is_email_local(text[j])) {
            ++j;
        }
        std::size_t match_end = 0;
        if (j < text.size() && text[j] == '@') {
            const std::size_t d = j + 1;
            std::size_t e = d;
            while (e < text.size() && (is_alnum(text[e]) || text[e] == '.' || text[e] == '-')) {
                ++e;
            }
            // The greedy domain: the last '.' with a character before it and
            // two or more letters after it.
            for (std::size_t k = e; k-- > d + 1;) {
                if (text[k] != '.') {
                    continue;
                }
                std::size_t n = k + 1;
                while (n < e && is_alpha(text[n])) {
                    ++n;
                }
                if (n - (k + 1) >= 2) {
                    match_end = n;
                    break;
                }
            }
        }
        if (match_end > 0) {
            out += "[email]";
            i = match_end;
        } else {
            // No start inside this run can match: the same '@' and domain.
            out.append(text, i, j - i);
            i = j;
        }
    }
    return out;
}

} // namespace

std::string scrub(const std::string& input) {
    if (input.empty()) {
        return input;
    }
    static const regex bearer(R"(\bBearer\s+[A-Za-z0-9\-._~+/]+=*)", ECMAScript | icase);
    static const regex jwt(R"(\beyJ[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]*)");
    static const regex gt_key(R"(\bgt_[A-Za-z0-9_]+)");
    // A home folder is the whole segment up to the next slash, quote, <, >,
    // ':' or end of line, spaces included (contract 5): a name can be Jo Ann.
    static const regex home_windows(
        R"([A-Za-z]:[\\/](?:Users|Documents and Settings)[\\/][^/\\'"<>:\r\n]*)", ECMAScript | icase);
    static const regex home_unix(R"(/(?:Users|home)/[^/\\'"<>:\r\n]*)");
    static const regex ipv4(R"(\b(?:\d{1,3}\.){3}\d{1,3}\b)");
    static const regex ipv6_full(R"(\b(?:[0-9a-f]{1,4}:){7}[0-9a-f]{1,4}\b)", ECMAScript | icase);
    static const regex ipv6_short(
        R"((?:\b[0-9a-f]{1,4}(?::[0-9a-f]{1,4}){0,6})?::(?:[0-9a-f]{1,4}(?::[0-9a-f]{1,4}){0,6}\b)?(?::?\[ip\])?)",
        ECMAScript | icase);

    // std::regex has no lookbehind, so a rule that starts with a repeated
    // class rescans a long run from every position (quadratic). Each rule
    // runs only when the text holds the character it cannot match without,
    // which changes no output and keeps one long word-shaped run cheap.
    const auto has = [](const std::string& text, const char* needle) {
        return text.find(needle) != std::string::npos;
    };
    std::string out = has(input, "://") ? replace_urls(input) : input;
    std::string folded = out;
    for (char& c : folded) {
        c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    if (has(folded, "bearer")) {
        out = std::regex_replace(out, bearer, "[token]");
    }
    if (has(out, "eyJ")) {
        out = std::regex_replace(out, jwt, "[token]");
    }
    if (has(out, "gt_")) {
        out = std::regex_replace(out, gt_key, "[token]");
    }
    if (has(out, "@")) {
        out = replace_emails(out);
    }
    if (has(out, ":")) {
        out = std::regex_replace(out, home_windows, "~");
    }
    if (has(out, "/")) {
        out = std::regex_replace(out, home_unix, "~");
    }
    if (has(out, ".")) {
        out = std::regex_replace(out, ipv4, "[ip]");
    }
    if (has(out, ":")) {
        out = std::regex_replace(out, ipv6_full, "[ip]");
        out = replace_each(out, ipv6_short, [](const std::smatch& m) {
            const std::string text = m.str(0);
            // A short form ending in an IPv4 address the IPv4 rule already
            // replaced (::ffff:[ip], ::[ip]) is one address (contract version 8).
            const bool ends_in_ip = text.size() >= 4 && text.compare(text.size() - 4, 4, "[ip]") == 0;
            return has_digit(text) || ends_in_ip ? std::string("[ip]") : text;
        });
    }
    return scrub_long_runs(out);
}

std::string scrub_field(const std::string& text, std::size_t limit) {
    return cut_chars(scrub(cut_chars(text, 4 * limit)), limit);
}

std::string message_template(const std::string& message) {
    static const regex uuid(
        R"([0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12})");
    static const regex url(R"(\b[a-zA-Z][a-zA-Z0-9+.-]*://\S+)");
    static const regex quoted(R"("[^"]*"|'[^']*')");
    static const regex hex(R"(\b[0-9a-fA-F]{8,}\b)");
    static const regex number(R"(\d+(\.\d+)?)");
    std::string out = std::regex_replace(message, uuid, "<uuid>");
    out = std::regex_replace(out, url, "<url>");
    out = std::regex_replace(out, quoted, "<str>");
    out = std::regex_replace(out, hex, "<hex>");
    return std::regex_replace(out, number, "<n>");
}

// --- Caps ---------------------------------------------------------------------

bool CaptureLimiter::allow(const std::string& key, double now_seconds) {
    if (captured_ >= captures_per_run) {
        return false;
    }
    auto found = by_key_.find(key);
    if (found != by_key_.end() && found->second >= captures_per_key) {
        return false;
    }
    if (tokens_at_ >= 0.0 && now_seconds > tokens_at_) {
        tokens_ = std::min(static_cast<double>(captures_per_minute),
                           tokens_ + (now_seconds - tokens_at_) * captures_per_minute / 60.0);
    }
    tokens_at_ = now_seconds;
    if (tokens_ < 1.0) {
        return false;
    }
    tokens_ -= 1.0;
    ++captured_;
    ++by_key_[key];
    return true;
}

bool CaptureLimiter::has_room(double now_seconds) const {
    if (captured_ >= captures_per_run) {
        return false;
    }
    double tokens = tokens_;
    if (tokens_at_ >= 0.0 && now_seconds > tokens_at_) {
        tokens = std::min(static_cast<double>(captures_per_minute),
                          tokens + (now_seconds - tokens_at_) * captures_per_minute / 60.0);
    }
    return tokens >= 1.0;
}

bool CaptureLimiter::take_trail() {
    if (trails_ >= trails_per_run) {
        return false;
    }
    ++trails_;
    return true;
}

void CaptureLimiter::reset() {
    *this = CaptureLimiter();
}

// --- Trail ----------------------------------------------------------------------

std::string Trail::format_line(long long ms_since_start, const std::string& level,
                               const std::string& text) {
    std::string flat = text;
    std::replace(flat.begin(), flat.end(), '\n', ' ');
    std::replace(flat.begin(), flat.end(), '\r', ' ');
    flat = trim(scrub_field(flat, trail_line_chars));
    if (flat.empty()) {
        return flat;
    }
    const std::string line =
        "+" + std::to_string(std::max(0LL, ms_since_start)) + " " + level + " " + flat;
    return cut_chars(line, trail_line_chars);
}

void Trail::push(std::string line) {
    if (line.empty()) {
        return;
    }
    lines_.push_back(std::move(line));
    while (lines_.size() > trail_lines) {
        lines_.pop_front();
    }
}

bool prepare_capture(const std::string& severity, const std::string& source,
                     const std::string& type, const std::string& raw_message,
                     const std::string& raw_stack, long long timestamp, PreparedCapture& out) {
    out.message = trim(scrub_field(raw_message, error_message_chars));
    if (out.message.empty()) {
        return false;
    }
    out.severity = severity;
    out.source = source;
    out.type = scrub_field(type, error_type_chars);
    out.stack = scrub_field(raw_stack, error_stack_chars);
    out.timestamp = timestamp;
    out.key = out.type + "|" + message_template(out.message) + "|" +
              out.stack.substr(0, out.stack.find('\n'));
    return true;
}

std::string Trail::text() const {
    std::size_t first = 0;
    for (;;) {
        std::string joined;
        std::size_t chars = 0;
        for (std::size_t i = first; i < lines_.size(); ++i) {
            if (i > first) {
                joined.push_back('\n');
            }
            joined += lines_[i];
        }
        for (char c : joined) {
            chars += (static_cast<unsigned char>(c) & 0xC0) != 0x80 ? 1 : 0;
        }
        if (chars <= trail_chars || first + 1 >= lines_.size()) {
            return cut_chars(joined, trail_chars);
        }
        ++first;
    }
}

// --- Crash records ----------------------------------------------------------------

std::string serialize_crash(const CrashRecord& record) {
    json::ObjectWriter writer;
    writer.add("type", record.type)
        .add("message", record.message)
        .add("timestamp", record.timestamp);
    return writer.str() + "\n";
}

bool parse_crash(const std::string& text, CrashRecord& out) {
    const json::Value value = json::Value::parse(text);
    if (!value.is_object()) {
        return false;
    }
    out.type = cut_chars(value.get_string("type", ""), error_type_chars);
    out.message = cut_chars(value.get_string("message", ""), error_stack_chars);
    double timestamp = 0.0;
    out.timestamp = value.get_number("timestamp", timestamp) ? static_cast<long long>(timestamp) : 0;
    return !out.message.empty() || !out.type.empty();
}

std::string signal_name(int signal_number) {
    switch (signal_number) {
        case SIGSEGV:
            return "SIGSEGV";
        case SIGFPE:
            return "SIGFPE";
        case SIGILL:
            return "SIGILL";
        case SIGABRT:
            return "SIGABRT";
#if defined(SIGBUS)
        case SIGBUS:
            return "SIGBUS";
#endif
        default:
            return "SIG" + std::to_string(signal_number);
    }
}

bool parse_signal_record(const std::string& text, CrashRecord& out) {
    int number = 0;
    long long timestamp = 0;
    if (std::sscanf(text.c_str(), "signal %d %lld", &number, &timestamp) < 1 || number <= 0) {
        return false;
    }
    out.type = signal_name(number);
    out.message = "Fatal signal " + out.type;
    out.timestamp = timestamp;
    return true;
}

namespace {

std::string demangle(const char* name) {
#if defined(__GNUG__) || defined(__clang__)
    int status = 0;
    char* readable = abi::__cxa_demangle(name, nullptr, nullptr, &status);
    if (status == 0 && readable != nullptr) {
        std::string out = readable;
        std::free(readable);
        return out;
    }
#endif
    std::string out = name == nullptr ? "" : name;
    // MSVC writes "class std::runtime_error".
    for (const char* prefix : {"class ", "struct "}) {
        if (out.rfind(prefix, 0) == 0) {
            out.erase(0, std::strlen(prefix));
        }
    }
    return out;
}

} // namespace

CrashRecord describe_current_exception() {
    CrashRecord record;
    const std::exception_ptr active = std::current_exception();
    if (!active) {
        record.type = "std::terminate";
        record.message = "std::terminate called without an active exception";
        return record;
    }
    try {
        std::rethrow_exception(active);
    } catch (const std::exception& error) {
        record.type = demangle(typeid(error).name());
        record.message = error.what() == nullptr ? "" : error.what();
    } catch (const char* text) {
        record.type = "const char*";
        record.message = text == nullptr ? "" : text;
    } catch (const std::string& text) {
        record.type = "std::string";
        record.message = text;
    } catch (...) {
        record.type = "unknown";
    }
    if (trim(record.message).empty()) {
        record.message = "uncaught exception of type " + record.type;
    }
    record.type = cut_chars(record.type, error_type_chars);
    record.message = cut_chars(record.message, error_stack_chars);
    return record;
}

// --- Process wide hooks ------------------------------------------------------------

namespace {

constexpr std::size_t max_path = 2048;

std::mutex g_hook_mutex;
// std::set_terminate is per thread with the Microsoft runtime and process
// wide elsewhere, so the install state follows the same scope.
#if defined(_MSC_VER)
#define RAVENSIGHT_TERMINATE_SCOPE thread_local
#else
#define RAVENSIGHT_TERMINATE_SCOPE
#endif
RAVENSIGHT_TERMINATE_SCOPE std::terminate_handler g_previous_terminate = nullptr;
RAVENSIGHT_TERMINATE_SCOPE bool g_terminate_installed = false;
std::atomic<bool> g_terminate_armed{false};
std::atomic_flag g_in_terminate = ATOMIC_FLAG_INIT;
char g_terminate_path[max_path] = {0};
// Set once a record for this crash is on disk, so the SIGABRT that
// std::abort raises after the terminate handler does not write a second.
volatile std::sig_atomic_t g_crash_written = 0;

bool copy_path(char* target, const std::string& path) {
    if (path.empty() || path.size() >= max_path) {
        return false;
    }
    std::memcpy(target, path.c_str(), path.size() + 1);
    return true;
}

/// Writes the record readable by the player's account only (0600 on POSIX).
void write_now(const char* path, const std::string& text) {
#if defined(_WIN32)
    std::FILE* file = std::fopen(path, "wb");
#else
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    std::FILE* file = fd >= 0 ? fdopen(fd, "wb") : nullptr;
    if (file == nullptr && fd >= 0) {
        close(fd);
    }
#endif
    if (file == nullptr) {
        return;
    }
    std::fwrite(text.data(), 1, text.size(), file);
    std::fflush(file);
    std::fclose(file);
}

[[noreturn]] void on_terminate() {
    if (g_in_terminate.test_and_set()) {
        // Re-entered: another handler chained back to us. Stop here.
        std::abort();
    }
    if (g_terminate_armed.load()) {
        try {
            CrashRecord record = describe_current_exception();
            // Scrubbed before it touches the disk, cut to the field limits.
            record.type = scrub_field(record.type, error_type_chars);
            record.message = scrub_field(record.message, error_message_chars);
            record.timestamp = static_cast<long long>(std::time(nullptr));
            write_now(g_terminate_path, serialize_crash(record));
            g_crash_written = 1;
        } catch (...) {
            // Never let the capture path change how the game dies.
        }
    }
    const std::terminate_handler previous = g_previous_terminate;
    if (previous != nullptr && previous != &on_terminate) {
        previous();
    }
    std::abort();
}

} // namespace

bool install_terminate_handler(const std::string& path) {
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    if (!copy_path(g_terminate_path, path)) {
        return false;
    }
    ensure_directory(parent_dir(path));
    // Installed once: if a handler set after ours is on top, ours stays in
    // its chain and is only re-armed, so the two never call each other in a
    // loop.
    if (!g_terminate_installed) {
        const std::terminate_handler previous = std::set_terminate(&on_terminate);
        g_previous_terminate = previous == &on_terminate ? nullptr : previous;
        g_terminate_installed = true;
    }
    g_terminate_armed.store(true);
    return true;
}

void uninstall_terminate_handler() {
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    g_terminate_armed.store(false);
    if (g_terminate_installed && std::get_terminate() == &on_terminate) {
        std::set_terminate(g_previous_terminate);
        g_previous_terminate = nullptr;
        g_terminate_installed = false;
    }
}

void install_terminate_handler_on_this_thread() {
#if defined(_MSC_VER)
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    if (g_terminate_armed.load() && !g_terminate_installed) {
        const std::terminate_handler previous = std::set_terminate(&on_terminate);
        g_previous_terminate = previous == &on_terminate ? nullptr : previous;
        g_terminate_installed = true;
    }
#endif
}

bool terminate_handler_installed() {
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    return g_terminate_installed && g_terminate_armed.load() && std::get_terminate() == &on_terminate;
}

#if defined(RAVENSIGHT_POSIX_SIGNALS)

namespace {

const int g_signals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
constexpr int g_signal_count = 5;
struct sigaction g_old_actions[g_signal_count];
bool g_signals_installed = false;
volatile std::sig_atomic_t g_signals_armed = 0;
char g_signal_path[max_path] = {0};

/// Async-signal-safe: digits of a non-negative number into buf.
std::size_t write_digits(char* buf, long long value) {
    char tmp[24];
    std::size_t n = 0;
    if (value <= 0) {
        tmp[n++] = '0';
    }
    while (value > 0 && n < sizeof(tmp)) {
        tmp[n++] = static_cast<char>('0' + value % 10);
        value /= 10;
    }
    for (std::size_t i = 0; i < n; ++i) {
        buf[i] = tmp[n - 1 - i];
    }
    return n;
}

/// open, write and close only: all three are async-signal-safe.
void write_signal_record(int number) {
    if (!g_signals_armed || g_crash_written) {
        return;
    }
    g_crash_written = 1;
    const int fd = open(g_signal_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return;
    }
    char buf[64] = "signal ";
    std::size_t n = 7;
    n += write_digits(buf + n, number);
    buf[n++] = ' ';
    n += write_digits(buf + n, static_cast<long long>(time(nullptr)));
    buf[n++] = '\n';
    ssize_t ignored = write(fd, buf, n);
    (void)ignored;
    close(fd);
}

void on_signal(int number, siginfo_t* info, void* context) {
    int index = -1;
    for (int i = 0; i < g_signal_count; ++i) {
        if (g_signals[i] == number) {
            index = i;
        }
    }
    if (index < 0) {
        return;
    }
    // A handler that was there before runs first and decides. A managed
    // runtime (a scripting VM, a JIT, a wasm guard page) handles some of
    // these signals as part of normal running and either returns having
    // fixed things or jumps away: neither is a crash, so nothing is
    // written. If it did not recover, the fault repeats or it falls through
    // to the default action, which is where the record is written.
    struct sigaction& old = g_old_actions[index];
    if ((old.sa_flags & SA_SIGINFO) != 0 && old.sa_sigaction != nullptr) {
        old.sa_sigaction(number, info, context);
        return;
    }
    if ((old.sa_flags & SA_SIGINFO) == 0 && old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN &&
        old.sa_handler != nullptr) {
        old.sa_handler(number);
        return;
    }
    // The default action: the process is about to die. Record it, then put
    // the default back and raise again, so it dies exactly as it would have
    // without the SDK.
    write_signal_record(number);
    struct sigaction fallback;
    std::memset(&fallback, 0, sizeof(fallback));
    fallback.sa_handler = SIG_DFL;
    sigemptyset(&fallback.sa_mask);
    sigaction(number, &fallback, nullptr);
    raise(number);
}

/// A stack overflow faults on the guard page, where a handler has no stack
/// to run on. Give the installing thread an alternate signal stack unless
/// it already has one. Kept for the life of the process.
void ensure_alternate_stack() {
    stack_t current;
    std::memset(&current, 0, sizeof(current));
    if (sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE) == 0) {
        return; // the game (or a runtime) already set one
    }
    const std::size_t size = std::max<std::size_t>(static_cast<std::size_t>(SIGSTKSZ), 64 * 1024);
    void* memory = std::malloc(size);
    if (memory == nullptr) {
        return;
    }
    stack_t fresh;
    std::memset(&fresh, 0, sizeof(fresh));
    fresh.ss_sp = memory;
    fresh.ss_size = size;
    fresh.ss_flags = 0;
    if (sigaltstack(&fresh, nullptr) != 0) {
        std::free(memory);
    }
}

} // namespace

bool install_signal_handlers(const std::string& path) {
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    if (!copy_path(g_signal_path, path)) {
        return false;
    }
    if (g_signals_installed) {
        g_signals_armed = 1;
        return true;
    }
    ensure_directory(parent_dir(path));
    struct sigaction action;
    std::memset(&action, 0, sizeof(action));
    action.sa_sigaction = &on_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    ensure_alternate_stack();
    sigemptyset(&action.sa_mask);
    for (int i = 0; i < g_signal_count; ++i) {
        sigaction(g_signals[i], &action, &g_old_actions[i]);
    }
    g_signals_installed = true;
    g_signals_armed = 1;
    return true;
}

void uninstall_signal_handlers() {
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    g_signals_armed = 0;
    if (!g_signals_installed) {
        return;
    }
    bool restored_all = true;
    for (int i = 0; i < g_signal_count; ++i) {
        struct sigaction current;
        sigaction(g_signals[i], nullptr, &current);
        // Restore only where ours is still the handler; a handler installed
        // after ours keeps its place (and ours stays disarmed behind it, to
        // be re-armed rather than installed twice).
        if ((current.sa_flags & SA_SIGINFO) != 0 && current.sa_sigaction == &on_signal) {
            sigaction(g_signals[i], &g_old_actions[i], nullptr);
        } else {
            restored_all = false;
        }
    }
    g_signals_installed = !restored_all;
}

#else

bool install_signal_handlers(const std::string&) { return false; }
void uninstall_signal_handlers() {}

#endif

} // namespace detail
} // namespace ravensight
