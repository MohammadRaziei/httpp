# The cookie jar (ADR-0120, ADR-0121): the C++ httpp::cookie_jar, shared between the C++ and the Python side, so the rules (RFC 6265 matching,
# expiry, the Netscape file format) are written once. Included by httpp_python.pyx before client.pxi, because the clients take one.

cdef extern from "httpp/cookie_jar.hpp" namespace "httpp":
    cdef cppclass cpp_cookie_jar "httpp::cookie_jar":
        pass

cdef extern from *:
    """
    #include <ios>
    #include <memory>
    #include <stdexcept>
    #include <string>
    #include <vector>
    #include "httpp/client.hpp"
    #include "httpp/cookie_jar.hpp"
    #include "httpp/download.hpp"
    using httpp_py_jar = std::shared_ptr<httpp::cookie_jar>;
    static httpp_py_jar httpp_py_jar_new() { return std::make_shared<httpp::cookie_jar>(); }
    static std::size_t httpp_py_jar_size(const httpp_py_jar& j) { return j->size(); }
    static void httpp_py_jar_clear(const httpp_py_jar& j) { j->clear(); }
    static void httpp_py_jar_remove_expired(const httpp_py_jar& j) { j->remove_expired(); }
    static void httpp_py_jar_remove_session(const httpp_py_jar& j) { j->remove_session_cookies(); }
    // The file functions throw std::runtime_error; std::ios_base::failure is what Cython turns into OSError.
    static std::size_t httpp_py_jar_load(const httpp_py_jar& j, const std::string& file) {
        try { return httpp::netscape::load(*j, httpp::path(file)); } catch (const std::runtime_error& e) { throw std::ios_base::failure(e.what()); }
    }
    static void httpp_py_jar_save(const httpp_py_jar& j, const std::string& file) {
        try { httpp::netscape::save(*j, httpp::path(file)); } catch (const std::runtime_error& e) { throw std::ios_base::failure(e.what()); }
    }
    // One row per cookie: name, value, domain, path, expires (unix seconds, "" for a session cookie), secure, http_only, host_only ("1" or "0").
    static std::vector<std::vector<std::string>> httpp_py_jar_cookies(const httpp_py_jar& j) {
        std::vector<std::vector<std::string>> rows;
        for (const httpp::stored_cookie& c : j->cookies()) {
            const std::string expires = c.expires ? std::to_string(std::chrono::duration_cast<std::chrono::seconds>(c.expires->time_since_epoch()).count()) : std::string();
            rows.push_back({c.name, c.value, c.domain, c.path, expires, c.secure ? "1" : "0", c.http_only ? "1" : "0", c.host_only ? "1" : "0"});
        }
        return rows;
    }
    // The setter and the getter of configurable<>, for each class that has them.
    static void httpp_py_client_set_jar(httpp::client& c, const httpp_py_jar& j) { c.cookie_jar(j); }
    static httpp_py_jar httpp_py_client_get_jar(const httpp::client& c) { return c.cookie_jar(); }
    static void httpp_py_async_set_jar(httpp::async_client& c, const httpp_py_jar& j) { c.cookie_jar(j); }
    static httpp_py_jar httpp_py_async_get_jar(const httpp::async_client& c) { return c.cookie_jar(); }
    static void httpp_py_request_set_jar(httpp::request& r, const httpp_py_jar& j) { r.cookie_jar(j); }
    static void httpp_py_download_set_jar(httpp::download& d, const httpp_py_jar& j) { d.cookie_jar(j); }
    """
    shared_ptr[cpp_cookie_jar] py_jar_new "httpp_py_jar_new"() except +
    size_t py_jar_size "httpp_py_jar_size"(const shared_ptr[cpp_cookie_jar]&) except +
    void py_jar_clear "httpp_py_jar_clear"(const shared_ptr[cpp_cookie_jar]&) except +
    void py_jar_remove_expired "httpp_py_jar_remove_expired"(const shared_ptr[cpp_cookie_jar]&) except +
    void py_jar_remove_session "httpp_py_jar_remove_session"(const shared_ptr[cpp_cookie_jar]&) except +
    size_t py_jar_load "httpp_py_jar_load"(const shared_ptr[cpp_cookie_jar]&, const string&) except +
    void py_jar_save "httpp_py_jar_save"(const shared_ptr[cpp_cookie_jar]&, const string&) except +
    vector[vector[string]] py_jar_cookies "httpp_py_jar_cookies"(const shared_ptr[cpp_cookie_jar]&) except +
    void py_client_set_jar "httpp_py_client_set_jar"(cpp_client&, const shared_ptr[cpp_cookie_jar]&) except +
    shared_ptr[cpp_cookie_jar] py_client_get_jar "httpp_py_client_get_jar"(const cpp_client&) except +
    void py_async_set_jar "httpp_py_async_set_jar"(cpp_async_client&, const shared_ptr[cpp_cookie_jar]&) except +
    shared_ptr[cpp_cookie_jar] py_async_get_jar "httpp_py_async_get_jar"(const cpp_async_client&) except +
    void py_request_set_jar "httpp_py_request_set_jar"(cpp_curl_request&, const shared_ptr[cpp_cookie_jar]&) except +
    void py_download_set_jar "httpp_py_download_set_jar"(cpp_download&, const shared_ptr[cpp_cookie_jar]&) except +


cdef class CookieJar:
    """The cookies a client has received, kept and sent back as RFC 6265 describes (httpp::cookie_jar).

        jar = httpp.CookieJar()
        jar.load("cookies.txt")                          # the Netscape format, the one curl's -b and -c use
        c = httpp.Client("https://example.com", cookie_jar=jar)
        c.post("/login", data={"user": "ann"})           # Set-Cookie of the answer (a redirect's too) goes into the jar
        c.get("/account")                                # and the ones that belong there are sent
        jar.save("cookies.txt")

    A jar is shared, not copied: give it to several clients or requests and they are one session. It is safe to
    use from several threads. Without a jar nothing is kept, as before.
    """
    cdef shared_ptr[cpp_cookie_jar] _jar

    def __init__(self):
        self._jar = py_jar_new()

    def __len__(self):
        return py_jar_size(self._jar)

    def load(self, path):
        """Add the cookies of a Netscape cookie file (curl's format) that have not expired, and return how many. A line that is not a
        cookie is skipped. OSError when the file cannot be opened."""
        return py_jar_load(self._jar, os.fsencode(path))

    def save(self, path):
        """Write every cookie to a file in the Netscape format; session cookies get an expiry of 0, as curl writes them. OSError when it cannot be written."""
        py_jar_save(self._jar, os.fsencode(path))

    def clear(self):
        """Drop every cookie."""
        py_jar_clear(self._jar)

    def remove_expired(self):
        """Drop the cookies whose time has passed (a lookup never sends them anyway)."""
        py_jar_remove_expired(self._jar)

    def remove_session_cookies(self):
        """Drop the cookies that have no expiry (curl's -j)."""
        py_jar_remove_session(self._jar)

    def cookies(self):
        """A list of dicts, one per cookie: name, value, domain, path, expires (unix seconds, or None for a session cookie),
        secure, http_only, host_only."""
        cdef vector[vector[string]] rows = py_jar_cookies(self._jar)
        cdef vector[string] row
        cdef list found = []
        for row in rows:
            found.append({
                "name": row[0].decode("utf-8", "surrogateescape"),
                "value": row[1].decode("utf-8", "surrogateescape"),
                "domain": row[2].decode("utf-8", "surrogateescape"),
                "path": row[3].decode("utf-8", "surrogateescape"),
                "expires": int(row[4]) if row[4].size() else None,
                "secure": row[5] == b"1",
                "http_only": row[6] == b"1",
                "host_only": row[7] == b"1",
            })
        return found

    def __repr__(self):
        return f"<httpp.CookieJar with {len(self)} cookies>"


cdef shared_ptr[cpp_cookie_jar] _jar_of(object jar) except *:
    """The C++ jar of a CookieJar argument; an empty pointer for None (cookie handling off)."""
    cdef shared_ptr[cpp_cookie_jar] none
    if jar is None:
        return none
    if not isinstance(jar, CookieJar):
        raise TypeError("cookie_jar must be an httpp.CookieJar or None")
    return (<CookieJar>jar)._jar


cdef object _wrap_jar(shared_ptr[cpp_cookie_jar] jar):
    """A CookieJar around a C++ jar that is already shared (the same jar, so its cookies are the same); None for no jar."""
    if jar.get() == NULL:
        return None
    cdef CookieJar wrapped = CookieJar.__new__(CookieJar)
    wrapped._jar = jar
    return wrapped
