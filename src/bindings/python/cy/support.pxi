# Swagger UI, file browser and middleware mounts. Included by httpp_python.pyx (a textual include: the order of the includes matters).

cdef extern from "Python.h":
    int Py_IsInitialized() nogil

cdef extern from "httpp/swagger.hpp" namespace "httpp":
    cdef cppclass swagger_ui_asset_t "httpp::swagger_ui_asset":
        string_view content_type
        string_view data
        bint gzip
    const swagger_ui_asset_t* find_swagger_ui_asset(string_view name) noexcept
    cdef cppclass cpp_swagger "httpp::swagger":
        cpp_swagger(string openapi_url) except +
        cpp_swagger& title(string title)
        void mount(cpp_server s, const string& base) except +


cdef extern from "httpp/file_browser.hpp" namespace "httpp":
    cdef cppclass cpp_file_browser "httpp::file_browser":
        cpp_file_browser(const string& root) except +
        cpp_file_browser& title(string title)
        cpp_file_browser& accent(string colour) except +
        cpp_file_browser& search(bint on)
        cpp_file_browser& show_hidden(bint on)
        cpp_file_browser& show_dates(bint on)
        cpp_file_browser& max_entries(size_t count) except +
        cpp_file_browser& safe_mode(bint on)
        cpp_file_browser& zip(bint on)
        cpp_file_browser& powered_by(bint on)
        cpp_file_browser& max_zip_entries(size_t count) except +
        void mount(cpp_server s, const string& base) except +

# The three enum setters take the enum's number: the numbers are checked against the C++ enums right here, so a reordering there fails the build.
cdef extern from *:
    """
    static_assert(static_cast<int>(httpp::file_browser::theme_mode::system) == 0 && static_cast<int>(httpp::file_browser::theme_mode::light) == 1 &&
                  static_cast<int>(httpp::file_browser::theme_mode::dark) == 2, "update the Theme enum in cy/file_browser.pxi");
    static_assert(static_cast<int>(httpp::file_browser::view_mode::list) == 0 && static_cast<int>(httpp::file_browser::view_mode::grid) == 1,
                  "update the View enum in cy/file_browser.pxi");
    static_assert(static_cast<int>(httpp::file_browser::sort_key::name) == 0 && static_cast<int>(httpp::file_browser::sort_key::size) == 1 &&
                  static_cast<int>(httpp::file_browser::sort_key::date) == 2, "update the Sort enum in cy/file_browser.pxi");
    inline void httpp_python_fb_theme(httpp::file_browser& b, int v) { b.theme(static_cast<httpp::file_browser::theme_mode>(v)); }
    inline void httpp_python_fb_view(httpp::file_browser& b, int v) { b.layout(static_cast<httpp::file_browser::view_mode>(v)); }
    inline void httpp_python_fb_sort(httpp::file_browser& b, int v) { b.sort_by(static_cast<httpp::file_browser::sort_key>(v)); }
    """
    void fb_set_theme "httpp_python_fb_theme"(cpp_file_browser& b, int v)
    void fb_set_view "httpp_python_fb_view"(cpp_file_browser& b, int v)
    void fb_set_sort "httpp_python_fb_sort"(cpp_file_browser& b, int v)



cdef extern from "httpp/reverse_proxy.hpp" namespace "httpp":
    cdef cppclass cpp_reverse_proxy "httpp::reverse_proxy":
        cpp_reverse_proxy(const string& upstream) except +
        cpp_reverse_proxy& timeout(double seconds) except +
        cpp_reverse_proxy& connect_timeout(double seconds) except +
        cpp_reverse_proxy& idle_timeout(double seconds) except +
        cpp_reverse_proxy& preserve_host(bint on)
        cpp_reverse_proxy& verify(bint on)
        cpp_reverse_proxy& ca_file(const string& pem) except +
        void mount(cpp_server s, const string& base) except +


cdef extern from "httpp/server.hpp" namespace "httpp":
    cdef cppclass cpp_directory "httpp::directory":
        cpp_directory(const string& root) except +
        cpp_directory& index(bint on)
        cpp_directory& show_hidden(bint on)
        cpp_directory& show_dates(bint on)
        cpp_directory& download_active(bint on)
        cpp_directory& inline_active(bint on)
        void mount(cpp_server s, const string& base) except +

cdef extern from "httpp/middleware.hpp" namespace "httpp":
    cdef cppclass cpp_cors "httpp::cors":
        cpp_cors() except +
        cpp_cors& allow_origins(vector[string] v) except +
        cpp_cors& allow_origin_regex(string v) except +
        cpp_cors& allow_methods(vector[string] v) except +
        cpp_cors& allow_headers(vector[string] v) except +
        cpp_cors& allow_credentials(cbool v) except +
        cpp_cors& expose_headers(vector[string] v) except +
        cpp_cors& max_age(int v) except +
        void install(cpp_server& s) except +
    cdef cppclass cpp_trusted_host "httpp::trusted_host":
        cpp_trusted_host(vector[string] hosts) except +
        cpp_trusted_host& www_redirect(cbool v) except +
        void install(cpp_server& s) except +
    cdef cppclass cpp_forwarded_headers "httpp::forwarded_headers":
        cpp_forwarded_headers() except +
        cpp_forwarded_headers& trusted_proxies(vector[string] v) except +
        cpp_forwarded_headers& trust_forwarded_host(cbool v) except +
        void install(cpp_server& s) except +
    cdef cppclass cpp_https_redirect "httpp::https_redirect":
        cpp_https_redirect() except +
        cpp_https_redirect& trust_forwarded_proto(cbool v) except +
        void install(cpp_server& s) except +
    cdef cppclass cpp_basic_auth "httpp::basic_auth":
        cpp_basic_auth(string realm) except +
        cpp_basic_auth& realm(string v) except +
        cpp_basic_auth& users(vector[string] v) except +
        cpp_basic_auth& path_prefix(string v) except +
        void install(cpp_server& s) except +
    cdef cppclass cpp_bearer_auth "httpp::bearer_auth":
        cpp_bearer_auth(string realm) except +
        cpp_bearer_auth& realm(string v) except +
        cpp_bearer_auth& tokens(vector[string] v) except +
        cpp_bearer_auth& path_prefix(string v) except +
        void install(cpp_server& s) except +
    cdef cppclass cpp_rate_limit "httpp::rate_limit":
        cpp_rate_limit() except +
        cpp_rate_limit& rate(double v) except +
        cpp_rate_limit& burst(size_t v) except +
        cpp_rate_limit& max_clients(size_t v) except +
        void install(cpp_server& s) except +


# basic_auth's password check can be a Python callable. The middleware runs on a server thread, so the call takes the GIL; the callable is kept
# alive by the middleware (released with the GIL when the server goes). An exception in it is printed and becomes a 500 (never a pass).
cdef extern from *:
    """
    #include <Python.h>
    #include <functional>
    #include <memory>
    #include <stdexcept>
    #include <string>
    #include "httpp/middleware.hpp"
    typedef int (*httpp_py_verify_fn)(void*, const std::string&, const std::string&);
    static void httpp_py_set_verifier(httpp::basic_auth& b, void* ctx, httpp_py_verify_fn fn) {
        Py_INCREF(static_cast<PyObject*>(ctx));
        std::shared_ptr<void> hold(ctx, [](void* c) {
            if (!Py_IsInitialized()) return;
            PyGILState_STATE g = PyGILState_Ensure();
            Py_DECREF(static_cast<PyObject*>(c));
            PyGILState_Release(g);
        });
        b.verifier([hold, ctx, fn](const std::string& user, const std::string& password) {
            const int r = fn(ctx, user, password);
            if (r < 0) throw std::runtime_error("basic_auth: the verifier raised an exception");
            return r > 0;
        });
    }
    """
    ctypedef int (*verify_fn "httpp_py_verify_fn")(void*, const string&, const string&) noexcept nogil
    void httpp_py_set_verifier(cpp_basic_auth&, void*, verify_fn) except +


cdef int _verify_trampoline(void* ctx, const string& user, const string& password) noexcept nogil:
    if not Py_IsInitialized():
        return -1
    with gil:
        try:
            return 1 if (<object>ctx)(user.decode("utf-8", "surrogateescape"), password.decode("utf-8", "surrogateescape")) else 0
        except BaseException:
            traceback.print_exc()
            return -1


cdef extern from "httpp/server.hpp" namespace "httpp":
    const char* cpp_mime_type_for "httpp::mime_type_for"(const string& path)


def mime_type_for(path):
    """The Content-Type httpp uses for a file by its extension, the same table that mounted directories use (ADR-0047)."""
    cdef string p = os.fsencode(path)
    return cpp_mime_type_for(p).decode("ascii")


def _swagger_ui_asset(str name):
    """(stored bytes, content type, is_gzip) of one Swagger UI file compiled into libhttpp (see include/httpp/swagger.hpp),
    or None. The stored bytes are a gzip stream when is_gzip is true, not the file. They are copied out of the library's
    read-only data each call: cache the result."""
    cdef bytes key = name.encode("utf-8")
    cdef const swagger_ui_asset_t* a = find_swagger_ui_asset(string_view(<const char*>key, len(key)))
    if a == NULL:
        return None
    return (a.data.data()[:a.data.size()],
            a.content_type.data()[:a.content_type.size()].decode("ascii"),
            bool(a.gzip))


def parse_route(str path):
    """The segments of a route path as [(kind, text, type)]: ("lit", "users", "") or ("param", "id", "int").
    type is "str", "int" or "float". Raises ValueError for a malformed path. This is the router's own parser."""
    return [(k.decode(), t.decode(), ty.decode()) for k, t, ty in httpp_py_route_segments(path.encode())]


cdef extern from "httpp/proxy.hpp" namespace "httpp":
    optional[cpp_url] cpp_proxy_from_environment "httpp::proxy_from_environment"(const cpp_url& target) except +
    optional[cpp_url] cpp_resolve_proxy "httpp::resolve_proxy"(const cpp_url& target, const optional[string]& proxy,
                                                               const optional[string]& no_proxy) except +


cdef str _proxy_text(const cpp_url& proxy):
    # scheme://[login@]host:port, put together from the parts: url.str() adds a trailing "/" and always writes the credentials as
    # stored, and the proxy argument of a request is given back exactly as this text. (Before liburlparser 37f4d1d str() also dropped
    # the "//" of a SOCKS5 address; that part is fixed in the parser, the rest is why this is not just str().)
    cdef string user = cpp_url_username(proxy)
    cdef string password = cpp_url_password(proxy)
    text = cpp_url_scheme(proxy).decode("ascii") + "://"
    if user.size() > 0 or password.size() > 0:
        text += cpp_encode_component(user).decode("ascii")
        if password.size() > 0:
            text += ":" + cpp_encode_component(password).decode("ascii")
        text += "@"
    return text + cpp_url_host(proxy).decode("utf-8") + ":" + str(proxy.effective_port())


def proxy_from_environment(str url):
    """The proxy a program such as curl would use for `url`, read from the environment, or None for a direct connection.

    http:// URLs read http_proxy (lowercase only, like curl), https:// URLs https_proxy or HTTPS_PROXY, and either falls back to
    all_proxy or ALL_PROXY; no_proxy / NO_PROXY lists hosts that go direct. A request does not read the environment on its own: give
    the result to `proxy=` when you want that behavior (ADR-0067). Raises ValueError for a value that is not a usable proxy.

        httpp.Request(url, proxy=httpp.proxy_from_environment(url), method="GET").run()
    """
    cdef cpp_url target = cpp_parse_url(url.encode("utf-8"))
    cdef optional[cpp_url] found = cpp_proxy_from_environment(target)
    if not found.has_value():
        return None
    return _proxy_text(found.value())


def resolve_proxy(str url, proxy=None, no_proxy=None):
    """proxy_from_environment() with values you give: `proxy` replaces the proxy variables ('' means no proxy at all) and `no_proxy`
    replaces NO_PROXY ('' excludes nothing); None reads the environment for that part. The no_proxy list applies to a given proxy too."""
    cdef cpp_url target = cpp_parse_url(url.encode("utf-8"))
    cdef string proxy_text
    cdef string no_proxy_text
    cdef optional[string] given_proxy
    cdef optional[string] given_no_proxy
    cdef optional[cpp_url] found
    if proxy is not None:
        proxy_text = (<str>proxy).encode("utf-8")
        given_proxy.emplace(proxy_text)
    if no_proxy is not None:
        no_proxy_text = (<str>no_proxy).encode("utf-8")
        given_no_proxy.emplace(no_proxy_text)
    found = cpp_resolve_proxy(target, given_proxy, given_no_proxy)
    if not found.has_value():
        return None
    return _proxy_text(found.value())


# What an abort says. A C++ exception nobody caught on a network or pool thread ends in std::terminate, which on Windows (MSVC)
# prints nothing: the log of a CI run showed only "Fatal Python error: Aborted". This handler writes the exception first, then
# calls the one that was there before (or abort()). Set once, at import.
cdef extern from *:
    """
    #include <cstdio>
    #include <cstdlib>
    #include <exception>
    #include <typeinfo>
    namespace {
    std::terminate_handler httpp_py_previous_terminate = nullptr;
    void httpp_py_report_terminate() {
        std::fputs("httpp: std::terminate: ", stderr);
        try {
            if (std::exception_ptr e = std::current_exception()) std::rethrow_exception(e);
            std::fputs("called with no exception in flight", stderr);
        } catch (const std::exception& ex) {
            std::fprintf(stderr, "uncaught %s: %s", typeid(ex).name(), ex.what());
        } catch (...) {
            std::fputs("uncaught exception of an unknown type", stderr);
        }
        std::fputs("\\n", stderr);
        std::fflush(stderr);
        if (httpp_py_previous_terminate && httpp_py_previous_terminate != httpp_py_report_terminate) httpp_py_previous_terminate();
        std::abort();
    }
    }
    static void httpp_py_install_terminate_report() {
        static bool done = false;
        if (done) return;
        done = true;
        httpp_py_previous_terminate = std::set_terminate(httpp_py_report_terminate);
    }
    """
    void httpp_py_install_terminate_report() noexcept


httpp_py_install_terminate_report()
