#include "internal/tls_session.hpp"
#include "httpp/path.hpp"

#include <mbedtls/error.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <wincrypt.h>
#elif defined(__APPLE__)
#  include <CoreFoundation/CoreFoundation.h>
#  include <Security/Security.h>
#endif

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <cstring>
#include <mutex>
#include <string>

namespace httpp::detail {
namespace {

std::string mbed_error(int code) {
    char buf[200];
    mbedtls_strerror(code, buf, sizeof buf);
    return buf;
}

// The operating system's trusted roots, parsed into `crt`. Same sources as the sync client's
// cpp-httplib's (MIT, Copyright (c) Yuji Hirose; this part is derived from it, see src/third_party/README.md): Windows
// ROOT+CA stores, the macOS keychain, or the usual bundle files on Unix.
bool load_system_roots(mbedtls_x509_crt& crt) {
    bool loaded = false;
#ifdef _WIN32
    for (const wchar_t* name : {L"ROOT", L"CA"}) {
        HCERTSTORE store = CertOpenSystemStoreW(0, name);
        if (!store) continue;
        for (PCCERT_CONTEXT c = nullptr; (c = CertEnumCertificatesInStore(store, c)) != nullptr;)
            if (mbedtls_x509_crt_parse_der(&crt, c->pbCertEncoded, c->cbCertEncoded) == 0) loaded = true;
        CertCloseStore(store, 0);
    }
#elif defined(__APPLE__)
    const SecTrustSettingsDomain domains[] = {kSecTrustSettingsDomainSystem, kSecTrustSettingsDomainAdmin,
                                              kSecTrustSettingsDomainUser};
    for (auto domain : domains) {
        CFArrayRef certs = nullptr;
        if (SecTrustSettingsCopyCertificates(domain, &certs) != errSecSuccess || !certs) {
            if (certs) CFRelease(certs);
            continue;
        }
        for (CFIndex i = 0, n = CFArrayGetCount(certs); i < n; ++i) {
            CFDataRef der = SecCertificateCopyData((SecCertificateRef)CFArrayGetValueAtIndex(certs, i));
            if (!der) continue;
            if (mbedtls_x509_crt_parse_der(&crt, CFDataGetBytePtr(der), (size_t)CFDataGetLength(der)) == 0) loaded = true;
            CFRelease(der);
        }
        CFRelease(certs);
    }
#else
    for (const char* f : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                          "/etc/ssl/ca-bundle.pem", "/etc/pki/tls/cacert.pem", "/etc/ssl/cert.pem"})
        if (mbedtls_x509_crt_parse_file(&crt, f) >= 0) return true;
    for (const char* d : {"/etc/ssl/certs", "/etc/pki/tls/certs", "/usr/share/ca-certificates"})
        if (mbedtls_x509_crt_parse_path(&crt, d) >= 0) return true;
#endif
    return loaded;
}

} // namespace

// A server certificate must name its hosts in subjectAltName (RFC 6125, and the CA/Browser Forum since 2012): mbedtls falls back to the
// subject's CN when a certificate has no such extension, which browsers, Go and curl (with OpenSSL 1.1+) no longer do. The check runs for the
// end-entity certificate (depth 0) and fails the name check the same way a mismatch does.
static int require_san(void*, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
    if (depth == 0 && !mbedtls_x509_crt_has_ext_type(crt, MBEDTLS_X509_EXT_SUBJECT_ALT_NAME)) *flags |= MBEDTLS_X509_BADCERT_CN_MISMATCH;
    return 0;
}

struct tls_context {
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
    mbedtls_x509_crt own_crt;  // server only: the certificate chain we present
    mbedtls_pk_context own_key; // server only: its private key
    tls_context() {
        mbedtls_ssl_config_init(&conf);
        mbedtls_x509_crt_init(&ca);
        mbedtls_x509_crt_init(&own_crt);
        mbedtls_pk_init(&own_key);
    }
    ~tls_context() {
        mbedtls_ssl_config_free(&conf);
        mbedtls_x509_crt_free(&ca);
        mbedtls_x509_crt_free(&own_crt);
        mbedtls_pk_free(&own_key);
    }
    tls_context(const tls_context&) = delete;
    tls_context& operator=(const tls_context&) = delete;
};

std::shared_ptr<const tls_context> make_tls_context(bool verify, const std::string& ca_file, std::string& error) {
    static std::once_flag psa_once;
    static int psa_ok = 0;
    std::call_once(psa_once, [] { psa_ok = psa_crypto_init() == PSA_SUCCESS; });
    if (!psa_ok) { error = "cannot initialise the crypto backend"; return nullptr; }

    auto c = std::make_shared<tls_context>();
    int r = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT);
    if (r != 0) { error = mbed_error(r); return nullptr; }
    if (!verify) {
        mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_NONE);
        return c;
    }
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_verify(&c->conf, require_san, nullptr);
    if (!ca_file.empty()) {
        if ((r = mbedtls_x509_crt_parse_file(&c->ca, ca_file.c_str())) < 0) {
            error = "cannot read CA file '" + ca_file + "': " + mbed_error(r);
            return nullptr;
        }
    } else if (!load_system_roots(c->ca)) {
        error = "cannot load the system CA certificates";
        return nullptr;
    }
    mbedtls_ssl_conf_ca_chain(&c->conf, &c->ca, nullptr);
    return c;
}

namespace {
bool read_file(const std::string& file, std::string& out) {
    std::ifstream in(httpp::path(file).native(), std::ios::binary);
    if (!in) return false;
    char buf[4096];
    while (in.read(buf, sizeof buf) || in.gcount() > 0) out.append(buf, static_cast<std::size_t>(in.gcount()));
    return true;
}
} // namespace

std::shared_ptr<const tls_context> make_tls_server_context(const std::string& cert_file, const std::string& key_file,
                                                           const std::string& password, std::string& error) {
    static std::once_flag psa_once;
    static int psa_ok = 0;
    std::call_once(psa_once, [] { psa_ok = psa_crypto_init() == PSA_SUCCESS; });
    if (!psa_ok) { error = "cannot initialise the crypto backend"; return nullptr; }

    auto c = std::make_shared<tls_context>();
    std::string cert, key;
    if (!read_file(cert_file, cert)) { error = "cannot read the certificate file '" + cert_file + "'"; return nullptr; }
    if (!read_file(key_file, key)) { error = "cannot read the key file '" + key_file + "'"; return nullptr; }
    // PEM text must be NUL terminated for mbedtls (the length includes the NUL).
    int r = mbedtls_x509_crt_parse(&c->own_crt, reinterpret_cast<const unsigned char*>(cert.c_str()), cert.size() + 1);
    if (r != 0) { error = "cannot parse the certificate file '" + cert_file + "' (PEM expected): " + mbed_error(r); return nullptr; }
    r = mbedtls_pk_parse_key(&c->own_key, reinterpret_cast<const unsigned char*>(key.c_str()), key.size() + 1,
                             password.empty() ? nullptr : reinterpret_cast<const unsigned char*>(password.data()), password.size());
    if (r != 0) { error = "cannot parse the key file '" + key_file + "' (PEM expected" + (!password.empty() ? ", or the password is wrong, or the key is encrypted with 3DES, which is not supported: use AES"
                                                                                        : key.find("ENCRYPTED") != std::string::npos ? ", but the key is encrypted and no password was given" : "") + "): " + mbed_error(r); return nullptr; }
    {
        // The key belongs to the certificate when both give the same public key. Compared as DER rather than with mbedtls_pk_check_pair,
        // which signs and verifies a test message through PSA and fails for RSA keys in this build.
        unsigned char a[1024], b[1024];
        const int la = mbedtls_pk_write_pubkey_der(&c->own_crt.pk, a, sizeof a);
        const int lb = mbedtls_pk_write_pubkey_der(&c->own_key, b, sizeof b);
        if (la <= 0 || lb <= 0 || la != lb || std::memcmp(a + sizeof a - la, b + sizeof b - lb, static_cast<std::size_t>(la)) != 0) {
            error = "the key in '" + key_file + "' does not match the certificate in '" + cert_file + "'";
            return nullptr;
        }
    }
    r = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (r != 0) { error = mbed_error(r); return nullptr; }
    r = mbedtls_ssl_conf_own_cert(&c->conf, &c->own_crt, &c->own_key);
    if (r != 0) { error = "cannot use the certificate and key: " + mbed_error(r); return nullptr; }
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_NONE); // no client certificates
    return c;
}

struct tls_session::impl {
    std::shared_ptr<const tls_context> ctx; // keeps conf and trust roots alive
    mbedtls_ssl_context ssl;
    std::string in;        // ciphertext waiting to be consumed by mbedtls
    std::size_t in_pos = 0;
    std::string out;       // ciphertext waiting to be sent
    bool ready = false;
    bool starved = false;  // the last mbedtls call ran into an empty `in`: mbedtls really is waiting for the peer

    static int send_cb(void* p, const unsigned char* b, std::size_t n) {
        static_cast<impl*>(p)->out.append(reinterpret_cast<const char*>(b), n);
        return static_cast<int>(n);
    }
    static int recv_cb(void* p, unsigned char* b, std::size_t n) {
        auto* s = static_cast<impl*>(p);
        std::size_t avail = s->in.size() - s->in_pos;
        if (avail == 0) { s->starved = true; return MBEDTLS_ERR_SSL_WANT_READ; }
        std::size_t k = std::min(n, avail);
        std::memcpy(b, s->in.data() + s->in_pos, k);
        s->in_pos += k;
        if (s->in_pos == s->in.size()) { s->in.clear(); s->in_pos = 0; }
        return static_cast<int>(k);
    }
    // Only a WANT_READ that came from recv_cb means "send me more". mbedtls also returns WANT_READ by itself, after it has taken a
    // record off the input without producing any plaintext (a TLS 1.3 NewSessionTicket sets the message aside and answers WANT_READ,
    // a non-fatal alert is skipped the same way: ssl_msg.c). The caller must call again, whatever is or is not left in `in`; waiting
    // on the socket instead leaves the next record sitting in mbedtls. The cap only keeps a misbehaving peer from holding a thread.
    static constexpr int max_internal_wants = 64;
};

tls_session::tls_session(std::shared_ptr<const tls_context> ctx, const std::string& host)
    : impl_(std::make_unique<impl>()) {
    impl_->ctx = std::move(ctx);
    mbedtls_ssl_init(&impl_->ssl);
    int r = mbedtls_ssl_setup(&impl_->ssl, &impl_->ctx->conf);
    if (r == 0) r = mbedtls_ssl_set_hostname(&impl_->ssl, host.c_str()); // SNI + name check
    if (r != 0) { error_ = mbed_error(r); impl_.reset(); return; }
    mbedtls_ssl_set_bio(&impl_->ssl, impl_.get(), impl::send_cb, impl::recv_cb, nullptr);
}

tls_session::tls_session(std::shared_ptr<const tls_context> ctx) : impl_(std::make_unique<impl>()) {
    impl_->ctx = std::move(ctx);
    mbedtls_ssl_init(&impl_->ssl);
    int r = mbedtls_ssl_setup(&impl_->ssl, &impl_->ctx->conf);
    if (r != 0) { error_ = mbed_error(r); impl_.reset(); return; }
    mbedtls_ssl_set_bio(&impl_->ssl, impl_.get(), impl::send_cb, impl::recv_cb, nullptr);
}

void tls_session::close_notify() { if (impl_ && impl_->ready) mbedtls_ssl_close_notify(&impl_->ssl); }

tls_session::~tls_session() { if (impl_) mbedtls_ssl_free(&impl_->ssl); }

bool tls_session::ok() const { return impl_ != nullptr; }

void tls_session::feed(const char* data, std::size_t n) { impl_->in.append(data, n); }

std::string tls_session::take_output() { std::string s; s.swap(impl_->out); return s; }

std::string tls_session::description() const {
    if (!impl_) return {};
    const char* version = mbedtls_ssl_get_version(&impl_->ssl);
    const char* suite = mbedtls_ssl_get_ciphersuite(&impl_->ssl);
    std::string out = version ? version : "";
    if (suite) {
        // mbedtls spells it "TLS1-3-AES-128-GCM-SHA256" and "TLS-ECDHE-RSA-WITH-AES-128-GCM-SHA256"; the registered names (and curl) use
        // underscores and no "1-3".
        std::string name(suite);
        std::replace(name.begin(), name.end(), '-', '_');
        if (name.compare(0, 7, "TLS1_3_") == 0) name.replace(0, 7, "TLS_");
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out;
}

tls_session::result tls_session::handshake() {
    if (impl_->ready) return result::ok;
    for (int internal_wants = 0;;) {
        impl_->starved = false;
        int r = mbedtls_ssl_handshake(&impl_->ssl);
        if (r == 0) { impl_->ready = true; return result::ok; }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (r == MBEDTLS_ERR_SSL_WANT_READ && !impl_->starved && ++internal_wants < impl::max_internal_wants) continue; // see impl::max_internal_wants
            return result::more;
        }
        error_ = "TLS handshake failed: " + mbed_error(r);
        if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
            char buf[512];
            mbedtls_x509_crt_verify_info(buf, sizeof buf, "", mbedtls_ssl_get_verify_result(&impl_->ssl));
            std::string why = buf;
            while (!why.empty() && (why.back() == '\n' || why.back() == ' ')) why.pop_back();
            error_ += " (" + why + ")";
        }
        return result::failed;
    }
}

tls_session::result tls_session::write(const std::string& plain) {
    std::size_t off = 0;
    while (off < plain.size()) {
        int r = mbedtls_ssl_write(&impl_->ssl, reinterpret_cast<const unsigned char*>(plain.data()) + off,
                                  plain.size() - off);
        if (r > 0) { off += static_cast<std::size_t>(r); continue; }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue; // memory BIO: never blocks
        error_ = "TLS write failed: " + mbed_error(r);
        return result::failed;
    }
    return result::ok;
}

tls_session::result tls_session::read(std::string& plain) {
    unsigned char buf[16384];
    for (int internal_wants = 0;;) {
        impl_->starved = false;
        int r = mbedtls_ssl_read(&impl_->ssl, buf, sizeof buf);
        if (r > 0) { plain.append(reinterpret_cast<char*>(buf), static_cast<std::size_t>(r)); return result::ok; }
        if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue; // TLS 1.3, harmless
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (r == MBEDTLS_ERR_SSL_WANT_READ && !impl_->starved && ++internal_wants < impl::max_internal_wants) continue; // see impl::max_internal_wants
            return result::more;
        }
        if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return result::closed;
        error_ = "TLS read failed: " + mbed_error(r);
        return result::failed;
    }
}

} // namespace httpp::detail
