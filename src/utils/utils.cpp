#include "httpp/utils.hpp"

#include "internal/windows_text.hpp" // widen(), narrow()

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <vector>

#ifdef _WIN32
#  include <io.h>
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#    define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#  endif
#else
#  include <unistd.h>
#endif

namespace httpp::env {

namespace {

// One lock for every call here, in this module only: libhttpp_utils is one shared library, so there is one lock per process.
std::mutex& environment_lock() {
    static std::mutex lock;
    return lock;
}

} // namespace

#ifdef _WIN32

// ---- Windows: the CRT's wide environment (getenv() reads the same copy that _wputenv_s() writes) ------------------

// A name that cannot be a variable: empty, or with '=' (setenv() answers EINVAL for both on POSIX; _wputenv_s() takes a name with '=' and
// makes a variable nobody can read back). Refused here, so the answer is the same on every system.
bool bad_name(const std::string& name) { return name.empty() || name.find('=') != std::string::npos; }

std::optional<std::string> get(const std::string& name) {
    if (bad_name(name)) return std::nullopt;
    const std::wstring wide_name = detail::widen(name);
    std::lock_guard<std::mutex> hold(environment_lock());
    std::size_t needed = 0; // with the terminating null; 0 when the variable is not set
    if (_wgetenv_s(&needed, nullptr, 0, wide_name.c_str()) != 0 || needed == 0) return std::nullopt;
    std::wstring value(needed, L'\0');
    if (_wgetenv_s(&needed, &value[0], value.size(), wide_name.c_str()) != 0 || needed == 0) return std::nullopt;
    value.resize(needed - 1);
    return detail::narrow(value);
}

bool set(const std::string& name, const std::string& value) {
    if (bad_name(name)) return false;
    const std::wstring wide_name = detail::widen(name);
    const std::wstring wide_value = detail::widen(value);
    std::lock_guard<std::mutex> hold(environment_lock());
    return _wputenv_s(wide_name.c_str(), wide_value.c_str()) == 0; // an empty value removes the variable
}

bool unset(const std::string& name) { return set(name, std::string()); }

#else

// ---- POSIX -----------------------------------------------------------------------------------------------------

std::optional<std::string> get(const std::string& name) {
    std::lock_guard<std::mutex> hold(environment_lock());
    const char* value = std::getenv(name.c_str());
    if (!value) return std::nullopt;
    return std::string(value); // copied under the lock: a later set() may free what getenv() pointed to
}

bool set(const std::string& name, const std::string& value) {
    std::lock_guard<std::mutex> hold(environment_lock());
    return ::setenv(name.c_str(), value.c_str(), 1) == 0; // EINVAL for an empty name or one with '='
}

bool unset(const std::string& name) {
    std::lock_guard<std::mutex> hold(environment_lock());
    return ::unsetenv(name.c_str()) == 0;
}

#endif

// ---- the same everywhere ---------------------------------------------------------------------------------------

std::string first(std::initializer_list<const char*> names) {
    for (const char* name : names)
        if (auto value = get(name); value && !value->empty()) return std::move(*value);
    return std::string();
}

scope::scope(const std::string& name, const std::string& value) : name_(name), previous_(get(name)) { set(name_, value); }

scope::scope(const std::string& name) : name_(name), previous_(get(name)) { unset(name_); }

bool scope::restore() {
    if (!std::exchange(active_, false)) return false;
    return previous_ ? set(name_, *previous_) : unset(name_);
}

} // namespace httpp::env

// ---- .env files (ADR-0129) ----------------------------------------------------------------------------------------------------

namespace httpp::dotenv {

namespace {

// A value is kept as pieces until it is rendered: the text of a piece is literal, or the name of a variable to look up (with the text to use
// when it is not set or empty). Escapes are turned into characters while the pieces are made, so a `\$` can never be mistaken for a `${` later.
struct piece {
    std::string text;
    bool variable = false;
    std::string fallback;
};

struct assignment {
    std::string key;
    std::vector<piece> pieces;
};

[[noreturn]] void fail(std::size_t line, const std::string& what) { throw std::runtime_error("line " + std::to_string(line) + ": " + what); }

bool is_blank(char c) { return c == ' ' || c == '\t'; }
bool is_name_start(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
bool is_name_char(char c) { return is_name_start(c) || (c >= '0' && c <= '9'); }

bool is_name(const std::string& text) {
    if (text.empty() || !is_name_start(text[0])) return false;
    for (char c : text)
        if (!is_name_char(c)) return false;
    return true;
}

// `text` as pieces: `${NAME}` and `${NAME:-default}` become variable pieces; with `escapes` (double quotes) a backslash escape becomes its character.
std::vector<piece> make_pieces(const std::string& text, bool escapes, std::size_t line) {
    std::vector<piece> pieces;
    std::string literal;
    auto flush = [&] {
        if (literal.empty()) return;
        pieces.push_back(piece{std::move(literal), false, std::string()});
        literal.clear();
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (escapes && c == '\\' && i + 1 < text.size()) {
            const char next = text[i + 1];
            const char* from = "nrt\"\\$";
            const char* to = "\n\r\t\"\\$";
            const char* hit = std::strchr(from, next);
            if (next != '\0' && hit) {
                literal += to[hit - from];
                ++i;
            } else {
                literal += '\\'; // an escape we do not know stays as written; the next character is read on its own
            }
        } else if (c == '$' && i + 1 < text.size() && text[i + 1] == '{') {
            const std::size_t close = text.find('}', i + 2);
            if (close == std::string::npos) fail(line, "'${' is not closed by '}'");
            const std::string inner = text.substr(i + 2, close - (i + 2));
            const std::size_t dash = inner.find(":-");
            piece variable;
            variable.variable = true;
            variable.text = dash == std::string::npos ? inner : inner.substr(0, dash);
            if (dash != std::string::npos) variable.fallback = inner.substr(dash + 2);
            if (!is_name(variable.text)) fail(line, "'${" + inner + "}' does not name a variable");
            flush();
            pieces.push_back(std::move(variable));
            i = close;
        } else {
            literal += c;
        }
    }
    flush();
    return pieces;
}

// After a value: only blanks, or a comment, may follow.
void expect_end(const std::string& row, std::size_t pos, std::size_t line) {
    while (pos < row.size() && is_blank(row[pos])) ++pos;
    if (pos < row.size() && row[pos] != '#') fail(line, "unexpected text after the closing quote");
}

// Reads the whole text before anything is applied, so a bad line leaves the environment alone.
std::vector<assignment> scan(const std::string& text) {
    std::vector<assignment> assignments;
    std::size_t line = 0;
    std::size_t begin = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0; // a UTF-8 byte order mark
    while (begin <= text.size()) {
        std::size_t end = text.find('\n', begin);
        if (end == std::string::npos) end = text.size();
        std::string row = text.substr(begin, end - begin);
        begin = end + 1;
        ++line;
        if (!row.empty() && row.back() == '\r') row.pop_back();

        std::size_t pos = 0;
        while (pos < row.size() && is_blank(row[pos])) ++pos;
        if (pos == row.size() || row[pos] == '#') continue;

        if (row.compare(pos, 6, "export") == 0 && pos + 6 < row.size() && is_blank(row[pos + 6])) { // `export KEY=value`
            pos += 6;
            while (pos < row.size() && is_blank(row[pos])) ++pos;
        }

        const std::size_t key_start = pos;
        while (pos < row.size() && is_name_char(row[pos])) ++pos;
        const std::string key = row.substr(key_start, pos - key_start);
        if (!is_name(key)) fail(line, "expected a variable name (letters, digits and '_', not starting with a digit)");
        while (pos < row.size() && is_blank(row[pos])) ++pos;
        if (pos == row.size() || row[pos] != '=') fail(line, "expected '=' after '" + key + "'");
        ++pos;
        while (pos < row.size() && is_blank(row[pos])) ++pos;

        assignment item;
        item.key = key;
        if (pos < row.size() && row[pos] == '\'') { // literal
            const std::size_t close = row.find('\'', pos + 1);
            if (close == std::string::npos) fail(line, "single quote is not closed (a value is one line; use \\n inside double quotes)");
            const std::string value = row.substr(pos + 1, close - pos - 1);
            if (!value.empty()) item.pieces.push_back(piece{value, false, std::string()});
            expect_end(row, close + 1, line);
        } else if (pos < row.size() && row[pos] == '"') {
            std::size_t close = pos + 1;
            while (close < row.size() && row[close] != '"') close += row[close] == '\\' ? 2 : 1;
            if (close >= row.size()) fail(line, "double quote is not closed (a value is one line; use \\n inside double quotes)");
            item.pieces = make_pieces(row.substr(pos + 1, close - pos - 1), true, line);
            expect_end(row, close + 1, line);
        } else {
            std::size_t stop = pos;
            while (stop < row.size() && !(row[stop] == '#' && stop > 0 && is_blank(row[stop - 1]))) ++stop; // " #" starts a comment
            while (stop > pos && is_blank(row[stop - 1])) --stop;
            item.pieces = make_pieces(row.substr(pos, stop - pos), false, line);
        }
        assignments.push_back(std::move(item));
    }
    return assignments;
}

// The text of a value, with each variable piece looked up through `lookup`.
template <class Lookup> std::string render(const std::vector<piece>& pieces, Lookup&& lookup) {
    std::string out;
    for (const piece& p : pieces) {
        if (!p.variable) {
            out += p.text;
            continue;
        }
        const std::optional<std::string> found = lookup(p.text);
        if (found && !found->empty()) out += *found;
        else out += p.fallback; // not set or empty: the default, else nothing
    }
    return out;
}

} // namespace

std::vector<std::pair<std::string, std::string>> parse(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const assignment& item : scan(text)) {
        std::string value = render(item.pieces, [&](const std::string& name) -> std::optional<std::string> {
            for (auto it = out.rbegin(); it != out.rend(); ++it) // the earlier lines of this text first
                if (it->first == name) return it->second;
            return env::get(name);
        });
        out.emplace_back(item.key, std::move(value));
    }
    return out;
}

std::size_t apply(const std::string& text, bool override_existing) {
    const std::vector<assignment> assignments = scan(text); // a bad line throws here, before the first variable is touched
    std::vector<std::string> written; // the variables this call has set: a second line for one of them replaces the first
    for (const assignment& item : assignments) {
        const bool mine = std::find(written.begin(), written.end(), item.key) != written.end();
        if (!mine && !override_existing && env::get(item.key)) continue; // set before this call: it stays
        // The environment already holds what each earlier line of the file ended up as (its own value, or the one that was kept), so it is the
        // only place to look: a variable then has one value for the whole file.
        const std::string value = render(item.pieces, [](const std::string& name) { return env::get(name); });
        if (!env::set(item.key, value)) throw std::runtime_error("cannot set the variable " + item.key);
        if (!mine) written.push_back(item.key);
    }
    return written.size();
}

bool load(const path& file, bool override_existing) {
    if (!file.is_file()) return false;
    const std::string text = file.read_text(); // throws std::runtime_error when it cannot be read
    try {
        apply(text, override_existing);
    } catch (const std::runtime_error& e) {
        throw std::runtime_error(file.str() + ": " + e.what());
    }
    return true;
}

path find(const path& start, const std::string& name) {
    path dir = start.absolute();
    for (;;) {
        const path candidate = dir / name;
        if (candidate.is_file()) return candidate;
        if (dir.is_root() || dir.empty()) return path();
        const path above = dir.parent();
        if (above == dir) return path();
        dir = above;
    }
}

} // namespace httpp::dotenv

// ---- SHA-256 (FIPS 180-4) ------------------------------------------------------------------------------------------------------

namespace httpp {

namespace {

constexpr std::uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

inline std::uint32_t rotr(std::uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

// The running hash: whole 64-byte blocks go through compress() as they arrive, the rest waits in `block`.
class sha256_state {
public:
    void update(const void* data, std::size_t size) {
        if (size == 0) return;
        const auto* bytes = static_cast<const unsigned char*>(data);
        total_bytes_ += size;
        if (block_size_ > 0) { // finish the block that is waiting
            const std::size_t take = std::min(size, sizeof block_ - block_size_);
            std::memcpy(block_ + block_size_, bytes, take);
            block_size_ += take;
            bytes += take;
            size -= take;
            if (block_size_ < sizeof block_) return;
            compress(block_);
            block_size_ = 0;
        }
        for (; size >= sizeof block_; bytes += sizeof block_, size -= sizeof block_) compress(bytes);
        std::memcpy(block_, bytes, size); // the tail waits for more, or for finish()
        block_size_ = size;
    }

    std::string finish() { // the 64 lowercase hex characters; the object is spent afterwards
        const std::uint64_t bits = total_bytes_ * 8;
        unsigned char tail[sizeof block_ * 2] = {0}; // the waiting bytes, 0x80, zeros, the length: one block or two
        std::memcpy(tail, block_, block_size_);
        tail[block_size_] = 0x80;
        const std::size_t used = block_size_ + 1 + 8 <= sizeof block_ ? sizeof block_ : sizeof tail;
        for (int i = 0; i < 8; ++i) tail[used - 1 - i] = static_cast<unsigned char>(bits >> (8 * i));
        for (std::size_t at = 0; at < used; at += sizeof block_) compress(tail + at);
        static const char* const hex = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (std::uint32_t word : h_)
            for (int shift = 28; shift >= 0; shift -= 4) out += hex[(word >> shift) & 15];
        return out;
    }

private:
    void compress(const unsigned char* p) {
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (std::uint32_t(p[4 * i]) << 24) | (std::uint32_t(p[4 * i + 1]) << 16) | (std::uint32_t(p[4 * i + 2]) << 8) | std::uint32_t(p[4 * i + 3]);
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + sha256_k[i] + w[i];
            const std::uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
    }

    std::uint32_t h_[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    unsigned char block_[64];
    std::size_t block_size_ = 0;
    std::uint64_t total_bytes_ = 0;
};

constexpr std::size_t max_checksum_file_bytes = 1024;

bool is_hex(char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }

// The part of the text that is safe to put into an error message (an HTML page is not).
std::string preview(const std::string& text) {
    std::string out;
    for (char c : text.substr(0, 60)) out += std::isprint(static_cast<unsigned char>(c)) ? c : '.';
    return out;
}

} // namespace

std::string sha256_hex(const void* data, std::size_t size) {
    sha256_state h;
    h.update(data, size);
    return h.finish();
}

std::string sha256_file(const path& file) {
    std::ifstream in(file.native(), std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + file.str());
    sha256_state h;
    std::vector<char> buf(64 * 1024);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        if (in.gcount() > 0) h.update(buf.data(), static_cast<std::size_t>(in.gcount()));
    }
    if (!in.eof()) throw std::runtime_error("error while reading " + file.str());
    return h.finish();
}

std::string parse_sha256_checksum(const std::string& text, const std::string& file_name) {
    const std::string what = "not a valid checksum file (expected one line: <64 hex digits>[  <file name>]); starts with: '" +
                             preview(text) + "'";
    if (text.size() > max_checksum_file_bytes) throw std::runtime_error("Checksum file is too large to be one line. It is " + what);
    std::string line = text;
    if (!line.empty() && line.back() == '\n') line.pop_back();
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.find('\n') != std::string::npos || line.find('\r') != std::string::npos) {
        throw std::runtime_error("Checksum file has more than one line. It is " + what);
    }
    if (line.size() < 64) throw std::runtime_error("Checksum file is " + what);
    std::string digest;
    for (std::size_t i = 0; i < 64; ++i) {
        if (!is_hex(line[i])) throw std::runtime_error("Checksum file is " + what);
        digest += static_cast<char>(std::tolower(static_cast<unsigned char>(line[i])));
    }
    if (line.size() > 64) {
        std::size_t pos = 64;
        if (line[pos] != ' ' && line[pos] != '\t') throw std::runtime_error("Checksum file is " + what);
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        if (pos < line.size() && line[pos] == '*') ++pos;  // sha256sum's binary-mode marker
        const std::string name = line.substr(pos);
        if (name != file_name) throw std::runtime_error("Checksum file is for '" + name + "', not for '" + file_name + "'");
    }
    return digest;
}

} // namespace httpp

// ---- the end of a thread httpp started ------------------------------------------------------------------------------------------

namespace httpp {

namespace {
// One pointer per process (libhttpp_utils is one shared library). Set once, at import time of the Python binding, and read at every
// thread end, so an atomic with acquire/release is all it takes.
std::atomic<thread_exit_fn> g_thread_exit_hook{nullptr};
} // namespace

void set_thread_exit_hook(thread_exit_fn fn) noexcept { g_thread_exit_hook.store(fn, std::memory_order_release); }

void run_thread_exit_hook() noexcept {
    if (thread_exit_fn fn = g_thread_exit_hook.load(std::memory_order_acquire)) fn();
}

bool supports_color(std::FILE* stream) {
    if (!stream) return false;
    if (!env::first({"NO_COLOR"}).empty()) return false;   // https://no-color.org: set and not empty
    if (!env::first({"FORCE_COLOR"}).empty()) return true; // asked for, whatever the stream is
    if (env::first({"TERM"}) == "dumb") return false;
#ifdef _WIN32
    const int fd = _fileno(stream);
    if (fd < 0 || !_isatty(fd)) return false;
    const HANDLE console = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    DWORD mode = 0;
    if (console == INVALID_HANDLE_VALUE || !GetConsoleMode(console, &mode)) return false;
    return (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0 || SetConsoleMode(console, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
#else
    const int fd = ::fileno(stream);
    return fd >= 0 && ::isatty(fd) != 0;
#endif
}

} // namespace httpp
