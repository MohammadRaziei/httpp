// tls_session (src/core/tls_session.cpp) against an mbedtls TLS 1.3 server that lives in this file and talks through memory, so the
// tests choose exactly which bytes reach the client in one feed(). No sockets, no network.
//
// A TLS 1.3 server sends NewSessionTicket records right after the handshake and the response often follows in the same TCP segment.
// mbedtls answers WANT_READ after taking a ticket off the input although its BIO is not dry (ssl_msg.c), so read() has to tell
// "mbedtls wants more from the peer" from "mbedtls wants to be called again". These tests pin down that read() delivers all the
// plaintext however the ciphertext is cut, and that it asks for more (and does not spin) when there really is nothing left.
#include "utest/utest.h"
#include "internal/tls_session.hpp"
#include "test_certs.hpp"

#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ssl_ticket.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

using httpp::detail::make_tls_context;
using httpp::detail::tls_session;
using result = httpp::detail::tls_session::result;

namespace {

// A TLS 1.3 server whose input and output are strings. It sends `tickets` NewSessionTicket records after the handshake.
class memory_server {
public:
    explicit memory_server(std::uint16_t tickets) {
        psa_crypto_init();
        mbedtls_ssl_config_init(&conf_);
        mbedtls_x509_crt_init(&crt_);
        mbedtls_pk_init(&pk_);
        mbedtls_ssl_ticket_init(&ticket_);
        mbedtls_ssl_init(&ssl_);
        mbedtls_x509_crt_parse(&crt_, reinterpret_cast<const unsigned char*>(testcerts::good_cert), std::strlen(testcerts::good_cert) + 1);
        mbedtls_pk_parse_key(&pk_, reinterpret_cast<const unsigned char*>(testcerts::good_key), std::strlen(testcerts::good_key) + 1, nullptr, 0);
        mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
        mbedtls_ssl_conf_own_cert(&conf_, &crt_, &pk_);
        mbedtls_ssl_conf_min_tls_version(&conf_, MBEDTLS_SSL_VERSION_TLS1_3);
        mbedtls_ssl_ticket_setup(&ticket_, PSA_ALG_GCM, PSA_KEY_TYPE_AES, 256, 3600);
        mbedtls_ssl_conf_session_tickets_cb(&conf_, mbedtls_ssl_ticket_write, mbedtls_ssl_ticket_parse, &ticket_);
        mbedtls_ssl_conf_new_session_tickets(&conf_, tickets);
        mbedtls_ssl_setup(&ssl_, &conf_);
        mbedtls_ssl_set_bio(&ssl_, this, send_cb, recv_cb, nullptr);
    }
    ~memory_server() {
        mbedtls_ssl_free(&ssl_);
        mbedtls_ssl_ticket_free(&ticket_);
        mbedtls_ssl_config_free(&conf_);
        mbedtls_x509_crt_free(&crt_);
        mbedtls_pk_free(&pk_);
    }

    // Hands the client's bytes to the server and lets it run; returns what it wants to send back.
    std::string exchange(const std::string& from_client) {
        in_.append(from_client);
        if (!done_) {
            const int r = mbedtls_ssl_handshake(&ssl_);
            done_ = r == 0;
        }
        std::string out;
        out.swap(out_);
        return out;
    }
    bool handshake_done() const { return done_; }

    // Encrypts a response; the bytes come back from the next exchange() or from here.
    std::string respond(const std::string& plain) {
        mbedtls_ssl_write(&ssl_, reinterpret_cast<const unsigned char*>(plain.data()), plain.size());
        std::string out;
        out.swap(out_);
        return out;
    }

private:
    static int send_cb(void* p, const unsigned char* b, std::size_t n) {
        static_cast<memory_server*>(p)->out_.append(reinterpret_cast<const char*>(b), n);
        return static_cast<int>(n);
    }
    static int recv_cb(void* p, unsigned char* b, std::size_t n) {
        auto* s = static_cast<memory_server*>(p);
        const std::size_t avail = s->in_.size() - s->in_pos_;
        if (avail == 0) return MBEDTLS_ERR_SSL_WANT_READ;
        const std::size_t k = std::min(n, avail);
        std::memcpy(b, s->in_.data() + s->in_pos_, k);
        s->in_pos_ += k;
        return static_cast<int>(k);
    }

    mbedtls_ssl_config conf_;
    mbedtls_x509_crt crt_;
    mbedtls_pk_context pk_;
    mbedtls_ssl_ticket_context ticket_;
    mbedtls_ssl_context ssl_;
    std::string in_, out_;
    std::size_t in_pos_ = 0;
    bool done_ = false;
};

// A client session and a server joined through memory, with the handshake done. What the server sent after the client's Finished
// (the tickets) is left in `tickets`, not yet fed to the client.
struct connected {
    memory_server server;
    std::unique_ptr<tls_session> client;
    std::string tickets;
    bool ok = false;

    explicit connected(std::uint16_t ticket_count) : server(ticket_count) {
        std::string err;
        auto ctx = make_tls_context(false, "", err);
        if (!ctx) return;
        client = std::make_unique<tls_session>(std::move(ctx), "localhost");
        if (!client->ok()) return;
        for (int round = 0; round < 20; ++round) {
            const result r = client->handshake();
            if (r == result::failed) return;
            const std::string out = client->take_output();
            if (r == result::ok) { // the client is done: its Finished is in `out`; the server answers with the tickets
                tickets = server.exchange(out);
                ok = server.handshake_done();
                return;
            }
            const std::string reply = server.exchange(out);
            client->feed(reply.data(), reply.size());
        }
    }
};

} // namespace

UTEST(tls_session, a_response_that_arrives_in_the_same_chunk_as_the_session_tickets_is_read) {
    connected c(2);
    ASSERT_TRUE(c.ok);
    ASSERT_FALSE(c.tickets.empty());
    const std::string body = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi";
    const std::string chunk = c.tickets + c.server.respond(body); // one TCP segment
    c.client->feed(chunk.data(), chunk.size());
    std::string plain;
    ASSERT_TRUE(c.client->read(plain) == result::ok);
    ASSERT_STREQ(body.c_str(), plain.c_str());
}

UTEST(tls_session, a_response_that_follows_the_tickets_later_is_read_too) {
    connected c(2);
    ASSERT_TRUE(c.ok);
    c.client->feed(c.tickets.data(), c.tickets.size());
    std::string plain;
    ASSERT_TRUE(c.client->read(plain) == result::more); // only tickets so far: wait for the socket, never spin
    ASSERT_TRUE(plain.empty());
    const std::string body = "later";
    const std::string rest = c.server.respond(body);
    c.client->feed(rest.data(), rest.size());
    ASSERT_TRUE(c.client->read(plain) == result::ok);
    ASSERT_STREQ(body.c_str(), plain.c_str());
}

UTEST(tls_session, read_with_nothing_fed_asks_for_more_instead_of_spinning) {
    connected c(1);
    ASSERT_TRUE(c.ok);
    std::string plain;
    ASSERT_TRUE(c.client->read(plain) == result::more);
    ASSERT_TRUE(plain.empty());
}

namespace {

// What the engine does after every socket read: take plaintext until mbedtls wants more ciphertext.
result drain(tls_session& s, std::string& plain) {
    for (;;) {
        const result r = s.read(plain);
        if (r != result::ok) return r;
    }
}

} // namespace

// The wire is cut at every possible place: one byte at a time, or in pieces of a few bytes, as a slow network or a small read buffer
// would. Whatever the cuts, all of the plaintext has to come out, because nobody feeds the session again once the server is done.
UTEST(tls_session, the_response_comes_out_whatever_way_the_wire_is_cut) {
    const std::string part1 = "HTTP/1.1 200 OK\r\nContent-Length: 2000\r\n\r\n";
    const std::string part2(2000, 'x');
    for (const std::uint16_t tickets : {std::uint16_t(1), std::uint16_t(2)}) {
        for (const std::size_t cut : {std::size_t(1), std::size_t(2), std::size_t(5), std::size_t(7), std::size_t(64), std::size_t(300), std::size_t(5000)}) {
            connected c(tickets);
            ASSERT_TRUE(c.ok);
            std::string wire = c.tickets; // tickets, then two records; one statement each, the order of evaluation inside one expression is not defined
            wire += c.server.respond(part1);
            wire += c.server.respond(part2);
            std::string plain;
            for (std::size_t off = 0; off < wire.size(); off += cut) {
                const std::size_t n = std::min(cut, wire.size() - off);
                c.client->feed(wire.data() + off, n);
                const result r = drain(*c.client, plain);
                ASSERT_TRUE(r == result::more);
            }
            ASSERT_EQ(part1.size() + part2.size(), plain.size());
            ASSERT_TRUE(plain == part1 + part2);
        }
    }
}
