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

/// The length of the whitespace character at s[i], 0 when there is none:
/// JavaScript's \s, which the server uses (contract version 8): U+0009 to
/// U+000D, U+0020, U+00A0, U+1680, U+2000 to U+200A, U+2028, U+2029,
/// U+202F, U+205F, U+3000 and U+FEFF, decoded from UTF-8.
std::size_t space_len(const std::string& s, std::size_t i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c == ' ' || (c >= 0x09 && c <= 0x0D)) {
        return 1;
    }
    if (c < 0x80 || i + 1 >= s.size()) {
        return 0;
    }
    const auto b1 = static_cast<unsigned char>(s[i + 1]);
    if (c == 0xC2) {
        return b1 == 0xA0 ? 2 : 0;
    }
    if (i + 2 >= s.size()) {
        return 0;
    }
    const auto b2 = static_cast<unsigned char>(s[i + 2]);
    const bool space = (c == 0xE1 && b1 == 0x9A && b2 == 0x80) ||
                       (c == 0xE2 && b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8A) || b2 == 0xA8 || b2 == 0xA9 || b2 == 0xAF)) ||
                       (c == 0xE2 && b1 == 0x81 && b2 == 0x9F) || (c == 0xE3 && b1 == 0x80 && b2 == 0x80) ||
                       (c == 0xEF && b1 == 0xBB && b2 == 0xBF);
    return space ? 3 : 0;
}

/// A URL stop character: whitespace, a quote, '<' or '>'.
bool is_url_stop(const std::string& s, std::size_t i) {
    const char c = s[i];
    return c == '\'' || c == '"' || c == '<' || c == '>' || space_len(s, i) > 0;
}

/// From j, the end of [^\s/?#'"<>]* and the last '@' in it (npos if none).
std::size_t scan_userinfo(const std::string& s, std::size_t j, std::size_t& last_at) {
    last_at = std::string::npos;
    std::size_t k = j;
    for (; k < s.size(); ++k) {
        const char c = s[k];
        if (c == '/' || c == '?' || c == '#' || is_url_stop(s, k)) {
            break;
        }
        if (c == '@') {
            last_at = k;
        }
    }
    return k;
}

/// From j, the host and path [^\s?#'"<>]* (its end in path_end), then the
/// end of an optional query or fragment [?#][^\s'"<>]* (a '(' does not end it).
std::size_t scan_host_and_query(const std::string& s, std::size_t j, std::size_t& path_end) {
    std::size_t p = j;
    while (p < s.size() && s[p] != '?' && s[p] != '#' && !is_url_stop(s, p)) {
        ++p;
    }
    path_end = p;
    if (p < s.size() && (s[p] == '?' || s[p] == '#')) {
        while (p < s.size() && !is_url_stop(s, p)) {
            ++p;
        }
    }
    return p;
}

bool is_v7_scheme_byte(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' ||
           c == '.' || c == '-';
}

/// 1. scheme://[userinfo@]host/path[?query][#fragment] keeps scheme, host
/// and path. Version 7's rule, unchanged: the scheme starts with a letter
/// where the character before is not one of [a-z0-9+.-]. Userinfo goes up
/// to the LAST '@' before the path. Hand written and linear: one start per
/// run of the scheme alphabet.
std::string replace_urls(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (!is_v7_scheme_byte(s[i]) || (i > 0 && is_v7_scheme_byte(s[i - 1]))) {
            out.push_back(s[i++]);
            continue;
        }
        std::size_t j = i;
        while (j < s.size() && is_v7_scheme_byte(s[j])) {
            ++j;
        }
        const bool letter = (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= 'a' && s[i] <= 'z');
        if (!letter || s.compare(j, 3, "://") != 0) {
            out.append(s, i, j - i); // every start inside this run stops here too
            i = j;
            continue;
        }
        j += 3;
        out.append(s, i, j - i);
        std::size_t last_at = std::string::npos;
        scan_userinfo(s, j, last_at);
        if (last_at != std::string::npos) {
            j = last_at + 1; // drop user:password@
        }
        std::size_t path_end = j;
        const std::size_t end = scan_host_and_query(s, j, path_end);
        out.append(s, j, path_end - j);
        i = end;
    }
    return out;
}

bool is_continuation_byte(char ch) {
    return (static_cast<unsigned char>(ch) & 0xC0) == 0x80;
}

/// Whether the character that starts at byte i is a word character of the
/// last URL passes (contract version 8): an ASCII letter or digit, '_',
/// '+', '.', '-', or a character outside ASCII that is not whitespace.
bool is_scheme_word_at(const std::string& s, std::size_t i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
               c == '+' || c == '.' || c == '-';
    }
    return space_len(s, i) == 0;
}

/// The end of the (possibly empty) scheme word at i when "://" follows it,
/// or npos. A word starts only on a character boundary where the character
/// before is not a word character.
std::size_t scheme_word_end(const std::string& s, std::size_t i) {
    if (is_continuation_byte(s[i])) {
        return std::string::npos;
    }
    if (i > 0) {
        std::size_t k = i - 1;
        while (k > 0 && i - k < 4 && is_continuation_byte(s[k])) {
            --k;
        }
        if (is_scheme_word_at(s, k)) {
            return std::string::npos;
        }
    }
    std::size_t j = i;
    while (j < s.size() && (is_continuation_byte(s[j]) || is_scheme_word_at(s, j))) {
        ++j;
    }
    return s.compare(j, 3, "://") == 0 ? j + 3 : std::string::npos;
}

/// 13 and 14. The last URL passes (contract version 8), after the long
/// runs, so they only ever remove more than version 7 did. Pass A: every
/// word:// loses a userinfo ...@ right after it, without consuming the path
/// (a URL nested in another URL's path loses its password too). Pass B:
/// word://host/path loses its query and fragment wherever the word starts
/// (1.https://, a letter outside ASCII, [token]://, (://).
std::string replace_urls_last(const std::string& s) {
    std::string a;
    a.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const std::size_t j = scheme_word_end(s, i);
        std::size_t last_at = std::string::npos;
        if (j != std::string::npos) {
            scan_userinfo(s, j, last_at);
        }
        if (last_at == std::string::npos) {
            a.push_back(s[i++]);
            continue;
        }
        a.append(s, i, j - i);
        i = last_at + 1;
    }
    std::string out;
    out.reserve(a.size());
    for (std::size_t i = 0; i < a.size();) {
        const std::size_t j = scheme_word_end(a, i);
        if (j == std::string::npos) {
            out.push_back(a[i++]);
            continue;
        }
        std::size_t path_end = j;
        const std::size_t end = scan_host_and_query(a, j, path_end);
        out.append(a, i, path_end - i);
        i = end;
    }
    return out;
}

/// "Bearer" (any case) at an ASCII word boundary, whitespace (the server's
/// set), then [A-Za-z0-9\-._~+/]+ and any '=': the whole match is [token].
std::string replace_bearer(const std::string& s) {
    const auto word = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    };
    const auto token = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
               c == '.' || c == '_' || c == '~' || c == '+' || c == '/';
    };
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        bool hit = (i == 0 || !word(s[i - 1])) && i + 6 <= s.size();
        for (std::size_t k = 0; hit && k < 6; ++k) {
            const char c = s[i + k];
            hit = (c | 0x20) == "bearer"[k];
        }
        std::size_t j = i + 6;
        if (hit && (j >= s.size() || space_len(s, j) == 0)) {
            hit = false;
        }
        while (hit && j < s.size() && space_len(s, j) > 0) {
            j += space_len(s, j);
        }
        const std::size_t token_start = j;
        while (hit && j < s.size() && token(s[j])) {
            ++j;
        }
        if (!hit || j == token_start) {
            out.push_back(s[i++]);
            continue;
        }
        while (j < s.size() && s[j] == '=') {
            ++j;
        }
        out += "[token]";
        i = j;
    }
    return out;
}

/// eyJ at an ASCII word boundary, then [A-Za-z0-9_-]+ "." [A-Za-z0-9_-]+ "."
/// [A-Za-z0-9_-]* becomes [token], with version 7's exact output in linear
/// time (contract version 8): a failed start skips to the end of its first
/// [A-Za-z0-9_-] segment, because every later start in that segment fails
/// the same way.
std::string replace_jwts(const std::string& s) {
    const auto seg = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    };
    const auto word = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    };
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (s.compare(i, 3, "eyJ") != 0 || (i > 0 && word(s[i - 1]))) {
            out.push_back(s[i++]);
            continue;
        }
        std::size_t j = i + 3;
        while (j < s.size() && seg(s[j])) {
            ++j;
        }
        const std::size_t first_end = j;
        bool ok = j > i + 3 && j < s.size() && s[j] == '.';
        if (ok) {
            const std::size_t second = ++j;
            while (j < s.size() && seg(s[j])) {
                ++j;
            }
            ok = j > second && j < s.size() && s[j] == '.';
        }
        if (ok) {
            ++j;
            while (j < s.size() && seg(s[j])) {
                ++j;
            }
            out += "[token]";
            i = j;
        } else {
            out.append(s, i, first_end - i);
            i = first_end;
        }
    }
    return out;
}

/// (?<![0-9A-Fa-f:])[0-9A-Fa-f:]*:\[ip\] becomes [ip] when it holds "::"
/// (contract version 8): a short form that ended in an IPv4 address, which
/// the IPv4 rule already replaced (::ffff:[ip], ::[ip]). One start per run.
std::string replace_ipv6_mapped(const std::string& s) {
    const auto hex_colon = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == ':';
    };
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        if (!hex_colon(s[i]) || (i > 0 && hex_colon(s[i - 1]))) {
            out.push_back(s[i++]);
            continue;
        }
        std::size_t j = i;
        while (j < s.size() && hex_colon(s[j])) {
            ++j;
        }
        if (s[j - 1] == ':' && s.compare(j, 4, "[ip]") == 0) {
            bool doubled = false;
            for (std::size_t k = i; k + 1 < j && !doubled; ++k) {
                doubled = s[k] == ':' && s[k + 1] == ':';
            }
            out += doubled ? std::string("[ip]") : s.substr(i, j + 4 - i);
            i = j + 4;
        } else {
            out.append(s, i, j - i);
            i = j;
        }
    }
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

/// [A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,} anchored at i, with the
/// greedy domain (the last '.' with a character before it and two or more
/// letters after it): the match end, or npos. local_end is where the local
/// part's run ends, so a miss can skip to it.
std::size_t email_at(const std::string& text, std::size_t i, std::size_t& local_end) {
    std::size_t j = i;
    while (j < text.size() && is_email_local(text[j])) {
        ++j;
    }
    local_end = j;
    if (j == i || j >= text.size() || text[j] != '@') {
        return std::string::npos;
    }
    const std::size_t d = j + 1;
    std::size_t e = d;
    while (e < text.size() && (is_alnum(text[e]) || text[e] == '.' || text[e] == '-')) {
        ++e;
    }
    for (std::size_t k = e; k-- > d + 1;) {
        if (text[k] != '.') {
            continue;
        }
        std::size_t n = k + 1;
        while (n < e && is_alpha(text[n])) {
            ++n;
        }
        if (n - (k + 1) >= 2) {
            return n;
        }
    }
    return std::string::npos;
}

/// The email rule, version 7's exactly, as a linear scan: an address starts
/// only where the character before (in the original text, so not right
/// after a match either) is not a local part character, as the server's
/// lookbehind does.
std::string replace_emails(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        if (!is_email_local(text[i]) || (i > 0 && is_email_local(text[i - 1]))) {
            out.push_back(text[i++]);
            continue;
        }
        std::size_t local_end = i;
        const std::size_t end = email_at(text, i, local_end);
        if (end != std::string::npos) {
            out += "[email]";
            i = end;
        } else {
            // No start inside this run can match: the same '@' and domain.
            out.append(text, i, local_end - i);
            i = local_end;
        }
    }
    return out;
}

/// Glued emails (contract version 8), after the long runs: at the end of
/// every "[email]", an address that starts right there becomes "[email]"
/// too, as many times in a row as one is found. It starts only at an
/// "[email]", so it is linear.
std::string replace_glued_emails(const std::string& text) {
    static const std::string placeholder = "[email]";
    std::string out;
    std::size_t copied = 0;
    for (std::size_t at = text.find(placeholder); at != std::string::npos; at = text.find(placeholder, at)) {
        std::size_t end = at + placeholder.size();
        std::string glued;
        for (;;) {
            std::size_t local_end = end;
            const std::size_t next = email_at(text, end, local_end);
            if (next == std::string::npos) {
                break;
            }
            glued += placeholder;
            end = next;
        }
        if (!glued.empty()) {
            out.append(text, copied, at - copied);
            out += placeholder + glued;
            copied = end;
        }
        at = end;
    }
    if (copied == 0) {
        return text;
    }
    out.append(text, copied, std::string::npos);
    return out;
}

} // namespace

namespace {

/// One linear pass: at each index, match returns the end of a match (and
/// fills the replacement) or 0; on a miss it may set resume past the index
/// when no match can start before it.
template <typename Fn>
std::string scan_pass(const std::string& s, Fn match) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        std::string replacement;
        std::size_t resume = 0;
        const std::size_t end = match(i, replacement, resume);
        if (end > i) {
            out += replacement;
            i = end;
        } else if (resume > i + 1) {
            out.append(s, i, resume - i);
            i = resume;
        } else {
            out.push_back(s[i++]);
        }
    }
    return out;
}

bool is_word_byte(char c) {
    return is_alnum(c) || c == '_';
}

bool is_hex_byte(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool is_digit_byte(char c) {
    return c >= '0' && c <= '9';
}

/// An ASCII \b before s[i], given that s[i] is a word character.
bool boundary_before(const std::string& s, std::size_t i) {
    return i == 0 || !is_word_byte(s[i - 1]);
}

/// An ASCII \b at i, given that s[i - 1] is a word character.
bool boundary_at(const std::string& s, std::size_t i) {
    return i >= s.size() || !is_word_byte(s[i]);
}

/// ASCII case-insensitive literal at i (lit is lower case).
bool at_fold(const std::string& s, std::size_t i, const char* lit) {
    for (std::size_t k = 0; lit[k] != 0; ++k) {
        if (i + k >= s.size()) {
            return false;
        }
        char c = s[i + k];
        c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        if (c != lit[k]) {
            return false;
        }
    }
    return true;
}

/// Bytes of pred from i, at most limit counted.
template <typename Pred>
std::size_t run_of(const std::string& s, std::size_t i, Pred pred, std::size_t limit) {
    std::size_t n = 0;
    while (i + n < s.size() && n < limit && pred(s[i + n])) {
        ++n;
    }
    return n;
}

/// \bgt_[A-Za-z0-9_]+ becomes [token].
std::string replace_gt_keys(const std::string& s) {
    return scan_pass(s, [&s](std::size_t i, std::string& rep, std::size_t&) -> std::size_t {
        if (s.compare(i, 3, "gt_") != 0 || !boundary_before(s, i)) {
            return 0;
        }
        std::size_t j = i + 3;
        while (j < s.size() && is_word_byte(s[j])) {
            ++j;
        }
        if (j == i + 3) {
            return 0;
        }
        rep = "[token]";
        return j;
    });
}

/// A home folder name byte: anything but a separator, a quote, <, >, ':' or
/// a line break (contract 5: spaces included, a name can be Jo Ann).
bool is_home_name_byte(char c) {
    return c != '/' && c != '\\' && c != '\'' && c != '"' && c != '<' && c != '>' && c != ':' && c != '\r' &&
           c != '\n';
}

/// [A-Za-z]:[\\/](Users|Documents and Settings)[\\/]<name> becomes ~ (ASCII
/// case-insensitive, no \b before the drive letter: 1C:\Users\ann too).
std::string replace_windows_homes(const std::string& s) {
    return scan_pass(s, [&s](std::size_t i, std::string& rep, std::size_t&) -> std::size_t {
        if (!is_alpha(s[i]) || i + 2 >= s.size() || s[i + 1] != ':' || (s[i + 2] != '\\' && s[i + 2] != '/')) {
            return 0;
        }
        std::size_t j = i + 3;
        if (at_fold(s, j, "users")) {
            j += 5;
        } else if (at_fold(s, j, "documents and settings")) {
            j += 22;
        } else {
            return 0;
        }
        if (j >= s.size() || (s[j] != '\\' && s[j] != '/')) {
            return 0;
        }
        ++j; // the name may be empty (C:\Users\/x)
        while (j < s.size() && is_home_name_byte(s[j])) {
            ++j;
        }
        rep = "~";
        return j;
    });
}

/// /(Users|home)/<name> becomes ~ (case-sensitive, as on the server).
std::string replace_unix_homes(const std::string& s) {
    return scan_pass(s, [&s](std::size_t i, std::string& rep, std::size_t&) -> std::size_t {
        std::size_t j;
        if (s.compare(i, 7, "/Users/") == 0) {
            j = i + 7;
        } else if (s.compare(i, 6, "/home/") == 0) {
            j = i + 6;
        } else {
            return 0;
        }
        while (j < s.size() && is_home_name_byte(s[j])) {
            ++j;
        }
        rep = "~";
        return j;
    });
}

/// \b(\d{1,3}\.){3}\d{1,3}\b becomes [ip] (ASCII \b and digits).
std::string replace_ipv4(const std::string& s) {
    return scan_pass(s, [&s](std::size_t i, std::string& rep, std::size_t&) -> std::size_t {
        if (!is_digit_byte(s[i]) || !boundary_before(s, i)) {
            return 0;
        }
        std::size_t j = i;
        for (int group = 0; group < 4; ++group) {
            const std::size_t n = run_of(s, j, is_digit_byte, 4);
            if (n < 1 || n > 3) {
                return 0;
            }
            j += n;
            if (group < 3) {
                if (j >= s.size() || s[j] != '.') {
                    return 0;
                }
                ++j;
            }
        }
        if (!boundary_at(s, j)) {
            return 0;
        }
        rep = "[ip]";
        return j;
    });
}

/// \b([0-9a-f]{1,4}:){7}[0-9a-f]{1,4}\b becomes [ip], digit or not
/// (contract version 8): eight groups are an address.
std::string replace_ipv6_full(const std::string& s) {
    return scan_pass(s, [&s](std::size_t i, std::string& rep, std::size_t&) -> std::size_t {
        if (!is_hex_byte(s[i]) || !boundary_before(s, i)) {
            return 0;
        }
        std::size_t j = i;
        for (int group = 0; group < 8; ++group) {
            const std::size_t n = run_of(s, j, is_hex_byte, 5);
            if (n < 1 || n > 4) {
                return 0;
            }
            j += n;
            if (group < 7) {
                if (j >= s.size() || s[j] != ':') {
                    return 0;
                }
                ++j;
            }
        }
        if (!boundary_at(s, j)) {
            return 0;
        }
        rep = "[ip]";
        return j;
    });
}

/// (\b h(:h){0,6})? :: (h(:h){0,6}\b)? becomes [ip] only when the match has
/// a digit; a match without one is kept as it is (Face::Add). The same
/// matches as the server's expression, each start bounded: linear.
std::string replace_ipv6_short(const std::string& s) {
    return scan_pass(s, [&s](std::size_t i, std::string& rep, std::size_t&) -> std::size_t {
        std::size_t j = i;
        if (is_hex_byte(s[i]) && boundary_before(s, i)) {
            std::size_t k = i;
            for (int groups = 0; groups < 7;) {
                const std::size_t n = run_of(s, k, is_hex_byte, 5);
                if (n < 1 || n > 4) {
                    break;
                }
                k += n;
                ++groups;
                if (s.compare(k, 2, "::") == 0) {
                    j = k;
                    break;
                }
                if (k < s.size() && s[k] == ':' && groups < 7) {
                    ++k;
                    continue;
                }
                break;
            }
        }
        if (s.compare(j, 2, "::") != 0) {
            return 0;
        }
        j += 2;
        // The right part: the longest prefix of whole groups that ends on a
        // word boundary.
        std::size_t end = j;
        std::size_t k = j;
        for (int group = 0; group < 7; ++group) {
            const std::size_t n = run_of(s, k, is_hex_byte, 5);
            if (n < 1 || n > 4) {
                break;
            }
            k += n;
            if (boundary_at(s, k)) {
                end = k;
            }
            if (group < 6 && k + 1 < s.size() && s[k] == ':' && is_hex_byte(s[k + 1])) {
                ++k;
                continue;
            }
            break;
        }
        const std::string text = s.substr(i, end - i);
        rep = has_digit(text) ? std::string("[ip]") : text;
        return end;
    });
}

} // namespace

std::string scrub(const std::string& input) {
    if (input.empty()) {
        return input;
    }
    // Every rule is a hand-written linear scan (contract version 8), never
    // std::regex, which backtracks and, in libstdc++, recurses once per
    // repeated character. Each rule runs only when the text holds the
    // character it cannot match without, which changes no output.
    const auto has = [](const std::string& text, const char* needle) {
        return text.find(needle) != std::string::npos;
    };
    std::string out = has(input, "://") ? replace_urls(input) : input;
    std::string folded = out;
    for (char& c : folded) {
        c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    if (has(folded, "bearer")) {
        out = replace_bearer(out);
    }
    if (has(out, "eyJ")) {
        out = replace_jwts(out);
    }
    if (has(out, "gt_")) {
        out = replace_gt_keys(out);
    }
    if (has(out, "@")) {
        out = replace_emails(out);
    }
    if (has(out, ":")) {
        out = replace_windows_homes(out);
    }
    if (has(out, "/")) {
        out = replace_unix_homes(out);
    }
    if (has(out, ".")) {
        out = replace_ipv4(out);
    }
    if (has(out, ":")) {
        out = replace_ipv6_full(out);
        out = replace_ipv6_short(out);
    }
    out = scrub_long_runs(out);
    if (has(out, "[email]")) {
        out = replace_glued_emails(out);
    }
    // After the long runs (contract version 8 revision 3), so it can never
    // start inside a run and keep a secret's head.
    if (has(out, "[ip]")) {
        out = replace_ipv6_mapped(out);
    }
    return has(out, "://") ? replace_urls_last(out) : out;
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
