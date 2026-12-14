#include "httpp/path.hpp"

#include "httpp/utils.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>

#include "internal/windows_text.hpp" // windows.h, widen() and narrow()

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace httpp {

std::string path::clean(std::string text) {
#ifdef _WIN32
    for (auto& c : text) if (c == '\\') c = '/';
#endif
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '/' && !out.empty() && out.back() == '/') continue; // repeated separators
        out += c;
    }
    while (out.size() > 1 && out.back() == '/' && !(out.size() == 3 && out[1] == ':')) out.pop_back();
    return out;
}

#ifdef _WIN32

// ---- Windows (wide API; written without a Windows machine to run it on) ---------------------------------------

namespace {

using detail::narrow;
using detail::widen;

long long unix_seconds(const FILETIME& ft, long& nsec) {
    const unsigned long long ticks = (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; // 100 ns since 1601
    const unsigned long long since_unix = ticks >= 116444736000000000ULL ? ticks - 116444736000000000ULL : 0;
    nsec = static_cast<long>((since_unix % 10000000ULL) * 100);
    return static_cast<long long>(since_unix / 10000000ULL);
}

} // namespace

std::wstring path::native() const { return widen(text_); }

path::status path::stat() const {
    status out;
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(native().c_str(), GetFileExInfoStandard, &data)) return out;
    out.type = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? kind::directory : kind::file;
    out.size = static_cast<long long>((static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
    out.mtime = unix_seconds(data.ftLastWriteTime, out.mtime_nsec);
    return out;
}

path::status path::lstat() const { return stat(); }

path path::temp_dir() {
    const DWORD n = GetTempPathW(0, nullptr);
    if (n == 0) return cwd(); // no temp directory to name: the working directory is the least surprising place left
    std::wstring wide(n, L'\0');
    const DWORD got = GetTempPathW(n, &wide[0]);
    if (got == 0 || got >= n) return cwd();
    wide.resize(got);
    return path(narrow(wide)); // ends in '\\'; the constructor cleans that
}

path path::cwd() {
    const DWORD n = GetCurrentDirectoryW(0, nullptr);
    if (n == 0) return path();
    std::wstring wide(n, L'\0');
    const DWORD got = GetCurrentDirectoryW(n, &wide[0]);
    if (got == 0 || got >= n) return path();
    wide.resize(got);
    return path(narrow(wide)); // the constructor turns '\' into '/'
}

path path::resolve() const {
    const HANDLE h = CreateFileW(path(text_.empty() ? "." : text_).native().c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return path();
    std::wstring buf(512, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h, &buf[0], static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED);
    if (n >= buf.size()) {
        buf.assign(n + 1, L'\0');
        n = GetFinalPathNameByHandleW(h, &buf[0], static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED);
    }
    CloseHandle(h);
    if (n == 0 || n >= buf.size()) return path();
    buf.resize(n);
    if (buf.compare(0, 8, L"\\\\?\\UNC\\") == 0) buf = L"\\\\" + buf.substr(8); // \\?\UNC\server\share -> \\server\share
    else if (buf.compare(0, 4, L"\\\\?\\") == 0) buf = buf.substr(4);           // \\?\C:\x -> C:\x
    return path(narrow(buf));
}

bool path::iterdir(std::vector<path>& entries) const {
    WIN32_FIND_DATAW data;
    const HANDLE h = FindFirstFileW((*this / "*").native().c_str(), &data);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        const std::wstring name = data.cFileName;
        if (name != L"." && name != L"..") entries.push_back(*this / narrow(name));
    } while (FindNextFileW(h, &data));
    FindClose(h);
    return true;
}

bool path::mkdir() const { return CreateDirectoryW(native().c_str(), nullptr) != 0; }
bool path::rmdir() const { return RemoveDirectoryW(native().c_str()) != 0; }
bool path::unlink() const { return DeleteFileW(native().c_str()) != 0; }

bool path::rmtree() const {
    const std::wstring wide = native();
    const DWORD attrs = GetFileAttributesW(wide.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND; // never there
    }
    if (attrs & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(wide.c_str(), attrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY)); // both removals refuse it
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        // A directory link or junction is a reparse point: RemoveDirectoryW removes the link and leaves what it points to alone.
        if (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            std::vector<path> entries;
            if (iterdir(entries))
                for (const path& e : entries) e.rmtree();
        }
        return RemoveDirectoryW(wide.c_str()) != 0;
    }
    return DeleteFileW(wide.c_str()) != 0;
}

bool path::rename(const path& to) const {
    return MoveFileExW(native().c_str(), to.native().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool path::is_executable() const { return stat().type == kind::file; }

#else

// ---- POSIX ---------------------------------------------------------------------------------------------------

namespace {

path::status from_stat(const struct stat& st) {
    path::status out;
    if (S_ISREG(st.st_mode)) out.type = path::kind::file;
    else if (S_ISDIR(st.st_mode)) out.type = path::kind::directory;
    else out.type = path::kind::other;
    out.size = static_cast<long long>(st.st_size);
    out.mtime = static_cast<long long>(st.st_mtime);
#if defined(__APPLE__)
    out.mtime_nsec = static_cast<long>(st.st_mtimespec.tv_nsec);
#else
    out.mtime_nsec = static_cast<long>(st.st_mtim.tv_nsec);
#endif
    return out;
}

} // namespace

path::status path::stat() const {
    struct stat st;
    return ::stat(text_.c_str(), &st) == 0 ? from_stat(st) : status{};
}

path::status path::lstat() const {
    struct stat st;
    if (::lstat(text_.c_str(), &st) != 0) return status{};
    status out = from_stat(st);
    out.link = S_ISLNK(st.st_mode);
    if (out.link) out.type = kind::other; // what the link is, is stat()'s answer
    return out;
}

path path::temp_dir() {
    for (const char* name : {"TMPDIR", "TMP", "TEMP"})
        if (const auto value = env::get(name); value && !value->empty() && path(*value).is_dir()) return path(*value);
    return path("/tmp");
}

path path::cwd() {
    std::string buf(4096, '\0');
    while (!::getcwd(&buf[0], buf.size())) {
        if (errno != ERANGE || buf.size() > (1u << 20)) return path();
        buf.resize(buf.size() * 2);
    }
    buf.resize(buf.find('\0'));
    return path(buf);
}

path path::resolve() const {
    char* r = ::realpath(text_.empty() ? "." : text_.c_str(), nullptr);
    if (!r) return path();
    std::string out(r);
    std::free(r);
    return path(out);
}

bool path::iterdir(std::vector<path>& entries) const {
    DIR* d = ::opendir(text_.c_str());
    if (!d) return false;
    while (const dirent* e = ::readdir(d)) {
        const std::string name = e->d_name;
        if (name != "." && name != "..") entries.push_back(*this / name);
    }
    ::closedir(d);
    return true;
}

bool path::mkdir() const { return ::mkdir(text_.c_str(), 0777) == 0; }
bool path::rmdir() const { return ::rmdir(text_.c_str()) == 0; }
bool path::unlink() const { return ::unlink(text_.c_str()) == 0; }

bool path::rmtree() const {
    const status st = lstat();
    if (st.type == kind::missing) return true; // never there (a link, even a dangling one, is kind::other)
    if (st.type == kind::directory) {          // a link to a directory is kind::other, so it is never entered
        std::vector<path> entries;
        if (iterdir(entries))
            for (const path& e : entries) e.rmtree();
        return rmdir() || lstat().type == kind::missing; // another process may have removed it meanwhile
    }
    return unlink() || lstat().type == kind::missing;
}
bool path::rename(const path& to) const { return ::rename(text_.c_str(), to.text_.c_str()) == 0; }

bool path::is_executable() const { return stat().type == kind::file && ::access(text_.c_str(), X_OK) == 0; }

#endif

// ---- the same everywhere ---------------------------------------------------------------------------------------

namespace {

// A name part that does not repeat between threads (the counter) or between processes (a random number per process, drawn once).
std::string unique_token() {
    static const unsigned long long process_id = (static_cast<unsigned long long>(std::random_device{}()) << 32) ^ std::random_device{}();
    static std::atomic<unsigned long long> counter{0};
    return std::to_string(process_id) + "_" + std::to_string(++counter);
}

} // namespace

path path::absolute() const { return is_absolute() ? *this : cwd() / *this; }

std::string path::as_uri() const {
    static const char* hex = "0123456789ABCDEF";
    const std::string abs = absolute().text_;
    std::string out = "file://";
    if (abs.empty() || abs[0] != '/') out += '/'; // "C:/a" -> "file:///C:/a"
    for (unsigned char c : abs) {
        if ((c < 0x80 && std::isalnum(c)) || c == '/' || c == ':' || c == '-' || c == '.' || c == '_' || c == '~') out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

bool path::exists() const { return stat().type != kind::missing; }
bool path::is_file() const { return stat().type == kind::file; }
bool path::is_dir() const { return stat().type == kind::directory; }

long long path::size() const {
    const status i = stat();
    return i.type == kind::file ? i.size : -1;
}

#ifdef _WIN32
// Not std::ifstream here: it opens a file without FILE_SHARE_DELETE, and while one is open nobody can delete or rename that file (DeleteFileW
// fails with a sharing violation, and so does a rename). Reading a file must not keep its owner from removing it: a lock file that waiters
// read every few milliseconds and its owner deletes is the case that matters (file_lock). CreateFileW with all three sharing modes lets the
// reader be there without being in the way. The result is the same as the portable code below, byte for byte.
std::string path::read_text(std::size_t start, std::size_t end) const {
    // A file that another thread is replacing at this moment is "delete pending" for a short while, and opening it is refused with
    // ACCESS_DENIED or SHARING_VIOLATION. Those two are tried again a few times; a file that is not there (NOT_FOUND) is not.
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int attempt = 0;; ++attempt) {
        file = CreateFileW(native().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr); // a folder is refused here, as ifstream refuses it
        if (file != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        if (attempt >= 10 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION)) throw std::runtime_error("cannot read " + text_);
        Sleep(1);
    }
    struct closer { HANDLE h; ~closer() { CloseHandle(h); } } guard{file};
    if (end <= start) return std::string(); // (0, npos) is the whole file, so it does not come here
    if (start != 0) {
        LARGE_INTEGER to;
        to.QuadPart = static_cast<LONGLONG>(start);
        if (!SetFilePointerEx(file, to, nullptr, FILE_BEGIN)) return std::string(); // past what a file can be: nothing to read
    }
    std::size_t want = end - start; // npos - start does not overflow: end > start
    std::string text;
    char buf[65536];
    while (want > 0) {
        const DWORD ask = static_cast<DWORD>(want < sizeof buf ? want : sizeof buf);
        DWORD got = 0;
        if (!ReadFile(file, buf, ask, &got, nullptr) || got == 0) break; // the end of the file (or an error: what was read stays)
        text.append(buf, got);
        want -= got;
    }
    return text;
}
#else
std::string path::read_text(std::size_t start, std::size_t end) const {
    std::ifstream in(native(), std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + text_);
    if (start == 0 && end == npos) return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (end <= start) return std::string();
    in.seekg(static_cast<std::streamoff>(start));
    std::size_t want = end - start;  // npos - start does not overflow: end > start
    std::string text;
    char buf[8192];
    while (want > 0 && in) {
        in.read(buf, static_cast<std::streamsize>(want < sizeof buf ? want : sizeof buf));
        const std::size_t got = static_cast<std::size_t>(in.gcount());
        text.append(buf, got);
        want -= got;
        if (got == 0) break;
    }
    return text;
}
#endif

void path::write_text(const std::string& data) const {
    std::ofstream out(native(), std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write " + text_);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!out) throw std::runtime_error("cannot write " + text_);
}

void path::write_text_atomic(const std::string& data) const {
    const path tmp(text_ + ".tmp." + unique_token()); // a name that repeats would make two writers share a file
    try {
        tmp.write_text(data);
    } catch (...) {
        tmp.unlink();  // a failed write may have left a partial file
        throw;
    }
    bool replaced = tmp.rename(*this);
#ifdef _WIN32
    // Two writers replacing one file, or a reader opening it at that moment, make the replace fail for an instant (ACCESS_DENIED
    // while the old file is delete pending). Nothing is wrong with the file, so it is tried again a few times (ADR-0139).
    for (int attempt = 0; !replaced && attempt < 20; ++attempt) {
        Sleep(1);
        replaced = tmp.rename(*this);
    }
#endif
    if (!replaced) {
        tmp.unlink();
        throw std::runtime_error("cannot replace " + text_);
    }
}

// ---- parts, relative_to, match, glob (text-only first, then the disk) -----------------------------------------------

namespace {

std::size_t code_point_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c >> 5) == 0x6) return 2;
    if ((c >> 4) == 0xE) return 3;
    if ((c >> 3) == 0x1E) return 4;
    return 1; // a stray byte of invalid UTF-8 counts as one character
}

bool same_byte(char a, char b) {
#ifdef _WIN32
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
#endif
    return a == b;
}

// * matches any run of characters, ? exactly one (a whole UTF-8 character); everything else must be equal. One part of a path, so no '/'.
bool glob_match(const std::string& pat, const std::string& name) {
    const char* p = pat.data();
    const char* const pe = p + pat.size();
    const char* n = name.data();
    const char* const ne = n + name.size();
    const char* star_p = nullptr;
    const char* star_n = nullptr;
    const auto step = [ne](const char* at) {
        const std::size_t len = code_point_len(static_cast<unsigned char>(*at));
        return std::min<std::size_t>(len, static_cast<std::size_t>(ne - at));
    };
    while (n < ne) {
        if (p < pe && *p == '*') {
            star_p = p++;
            star_n = n;
        } else if (p < pe && *p == '?') {
            ++p;
            n += step(n);
        } else if (p < pe && same_byte(*p, *n)) {
            ++p;
            ++n;
        } else if (star_p) { // the last * takes one more character and the rest is tried again
            p = star_p + 1;
            star_n += step(star_n);
            n = star_n;
        } else {
            return false;
        }
    }
    while (p < pe && *p == '*') ++p;
    return p == pe;
}

bool has_wildcard(const std::string& part) { return part.find_first_of("*?") != std::string::npos; }

} // namespace

std::vector<std::string> path::parts() const {
    std::vector<std::string> out;
    if (text_.empty() || text_ == ".") return out;
    std::size_t i = 0;
    if (text_[0] == '/') {
        out.push_back("/");
        i = 1;
    } else if (text_.size() >= 3 && text_[1] == ':' && text_[2] == '/') {
        out.push_back(text_.substr(0, 3));
        i = 3;
    }
    while (i < text_.size()) {
        std::size_t j = text_.find('/', i);
        if (j == std::string::npos) j = text_.size();
        out.push_back(text_.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

path path::relative_to(const path& root) const {
    if (root.empty() || root.text_ == ".") return is_absolute() ? path() : *this;
    if (!is_relative_to(root)) return path();
    std::size_t n = root.text_.size();
    while (n > 0 && root.text_[n - 1] == '/') --n; // as in is_relative_to: "/data/" is "/data"; "/" and "C:/" keep "" and "C:"
    std::string rest = text_.substr(n);
    const std::size_t first = rest.find_first_not_of('/');
    rest = first == std::string::npos ? std::string() : rest.substr(first);
    return rest.empty() ? path(".") : path(rest);
}

bool path::match(const std::string& pattern) const {
    const path pat(pattern);
    if (pat.empty()) return false;
    const std::vector<std::string> want = pat.parts();
    const std::vector<std::string> have = parts();
    if (want.empty() || want.size() > have.size()) return false;
    if (pat.is_absolute() && want.size() != have.size()) return false; // an absolute pattern fits the whole path
    for (std::size_t i = 0; i < want.size(); ++i) {
        const std::string& w = want[want.size() - 1 - i];
        const std::string& h = have[have.size() - 1 - i];
        if (!glob_match(w, h)) return false;
    }
    return true;
}

std::vector<path> path::glob(const std::string& pattern) const {
    std::vector<path> found;
    const path pat(pattern);
    if (pat.empty() || pat.is_absolute() || pattern.find("**") != std::string::npos) return found;
    const std::vector<std::string> segments = pat.parts();
    if (segments.empty()) return found; // "."
    std::vector<path> level{*this};
    for (std::size_t i = 0; i < segments.size() && !level.empty(); ++i) {
        const std::string& segment = segments[i];
        const bool last = i + 1 == segments.size();
        std::vector<path> next;
        for (const path& dir : level) {
            if (!has_wildcard(segment)) { // a name: ask for it, no need to list the folder
                const path candidate = dir / segment;
                if (last ? candidate.exists() : candidate.is_dir()) next.push_back(candidate);
                continue;
            }
            std::vector<path> entries;
            if (!(dir.empty() ? path(".") : dir).iterdir(entries)) continue;
            for (const path& e : entries) {
                const path shown = dir.empty() ? path(e.name()) : e; // "." / name is not shown with its "./"
                if (glob_match(segment, e.name().str()) && (last || e.is_dir())) next.push_back(shown);
            }
        }
        level = std::move(next);
    }
    std::sort(level.begin(), level.end());
    return level;
}

// ---- path::reader (ADR-0115) -----------------------------------------------------------------------------------

path::reader::reader() noexcept : h_(-1), size_(0) {}
path::reader::reader(reader&& other) noexcept : h_(other.h_), size_(other.size_) {
    other.h_ = -1;
    other.size_ = 0;
}
path::reader& path::reader::operator=(reader&& other) noexcept {
    if (this != &other) {
        close();
        h_ = other.h_;
        size_ = other.size_;
        other.h_ = -1;
        other.size_ = 0;
    }
    return *this;
}
path::reader::~reader() { close(); }
bool path::reader::is_open() const { return h_ != -1; }
long long path::reader::size() const { return size_; }
long long path::reader::native_handle() const noexcept { return h_; }

#ifdef _WIN32
// The same sharing as read_text(): a file that is being read can still be deleted or replaced. (Written without a Windows machine to run it on.)
bool path::reader::open(const path& file) {
    close();
    HANDLE h = CreateFileW(file.native().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr); // the hint TransmitFile asks for; a read at an offset still works
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        CloseHandle(h);
        return false;
    }
    h_ = static_cast<long long>(reinterpret_cast<std::intptr_t>(h));
    size_ = (static_cast<long long>(info.nFileSizeHigh) << 32) | static_cast<long long>(info.nFileSizeLow);
    return true;
}

long long path::reader::read_at(long long offset, char* buf, std::size_t n) const {
    if (h_ == -1) return -1;
    const DWORD want = static_cast<DWORD>(n > 0x40000000u ? 0x40000000u : n); // ReadFile takes a DWORD
    OVERLAPPED ov = {};
    ov.Offset = static_cast<DWORD>(static_cast<unsigned long long>(offset) & 0xFFFFFFFFu);
    ov.OffsetHigh = static_cast<DWORD>(static_cast<unsigned long long>(offset) >> 32);
    DWORD got = 0;
    if (!ReadFile(reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(h_)), buf, want, &got, &ov)) return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return static_cast<long long>(got);
}

void path::reader::close() {
    if (h_ == -1) return;
    CloseHandle(reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(h_)));
    h_ = -1;
    size_ = 0;
}
#else
bool path::reader::open(const path& file) {
    close();
    int fd;
    do fd = ::open(file.native().c_str(), O_RDONLY | O_CLOEXEC);
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return false;
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    h_ = fd;
    size_ = static_cast<long long>(st.st_size);
    return true;
}

long long path::reader::read_at(long long offset, char* buf, std::size_t n) const {
    if (h_ == -1) return -1;
    for (;;) {
        const ssize_t r = ::pread(static_cast<int>(h_), buf, n, static_cast<off_t>(offset));
        if (r >= 0) return static_cast<long long>(r);
        if (errno != EINTR) return -1;
    }
}

void path::reader::close() {
    if (h_ == -1) return;
    ::close(static_cast<int>(h_));
    h_ = -1;
    size_ = 0;
}
#endif

temp_path::temp_path(const path& parent, const std::string& prefix) {
    if (parent.is_dir()) {
        // mkdir() is true only for the call that made the folder; a name taken in the meantime is bad luck, so try the next one
        for (int attempt = 0; attempt < 100; ++attempt) {
            path candidate = parent / (prefix + unique_token());
            if (candidate.mkdir()) {
                path_ = std::move(candidate);
                owned_ = true;
                return;
            }
        }
    }
    throw std::runtime_error("httpp::temp_path: cannot make a folder in '" + parent.str() + "'");
}

} // namespace httpp
