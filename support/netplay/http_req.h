// A small HTTP/1.0 client for Main's own threads (the lobby, the Satellaview
// broadcast, high scores, the member card): one request, waits in 200 ms
// steps that ask stop(), so a game or core change on the main thread is never
// held up by a slow server.
//
// TLS (SPEC.md 7, Encryption): every request tries TLS first (BearSSL, TLS
// 1.2). The server's certificate is taken by its fingerprint (SHA-256), not
// by an authority: the first time a server answers with TLS its fingerprint
// is kept (http_tls_setup's file, "host:port fingerprint" a line), and from
// then on only that certificate is taken and never plain HTTP. A server that
// has never answered with TLS (an older one) gets plain HTTP, and TLS is
// asked again every 30 minutes. Safe from any thread.
#ifndef HTTP_REQ_H
#define HTTP_REQ_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

// The status code (200, 304, 404, ...), or -1 when the server did not answer
// (or stop() said so, or the answer was larger than limit, or its certificate
// is not the one kept). body: the request body for a POST (ctype its
// Content-Type); out: the answer's body.
int http_request(const std::string &host, uint16_t port, const char *method, const std::string &path,
                 const std::string &body, const char *ctype, std::string *out, size_t limit,
                 const std::function<bool()> &stop);

std::string http_url_enc(const std::string &in);
// A GET whose answer goes on (the radio, a program's files): the body to
// on_data as it comes, until the server closes, on_data returns false or
// stop() says so. The status code (200, or 206 for a Range), or -1 when the
// server did not answer.
// head: the answer's header lines, filled before the first on_data (the
// radio's clock, X-Radio-At). extra: more request header lines, each ending
// in \r\n ("Range: bytes=N-\r\n").
int http_stream(const std::string &host, uint16_t port, const std::string &path,
                const std::function<bool(const char *, size_t)> &on_data,
                const std::function<bool()> &stop, std::string *head = nullptr,
                const std::string &extra = "");

// http_tls_setup: where the fingerprints are kept (Main: netplay/servers.txt;
// "": in memory only), and netplay.ini's server_pin= for its server (64 hex
// digits, spaces or colons allowed; it goes before the file's).
void http_tls_setup(const std::string &file, const std::string &host, uint16_t port, const std::string &pin);

// http_tls_known: the server's fingerprint is kept (it has answered with TLS,
// or server_pin= gives it): its REG and BYE carry http_h1 instead of the key.
bool http_tls_known(const std::string &host, uint16_t port);

// http_tls_message: one line for the OSD, once ("" nothing): a server whose
// certificate is not the one kept.
std::string http_tls_message();

// http_h1: a REG's or BYE's key field for a server known over TLS (SPEC.md 7):
// "h1:<nonce>:<mac>", the mac the first 16 bytes of HMAC-SHA256 with the key
// over the nonce (16 hex digits the server gave this address), a tab and msg
// (the packet without its key field), as hex.
std::string http_h1(const std::string &key, const std::string &nonce, const std::string &msg);

// http_t2: a REG's ticket field for a server whose hello said t2 (SPEC.md 7,
// Members), after "t2=": "<id>:<mac>", the id 16 hex digits of SHA-256 over "NPI1"
// and the ticket's hash (SHA-256 over "NPT1" and the ticket, as hex), the mac
// as http_h1's keyed with that hash. The ticket itself never travels.
std::string http_t2(const std::string &ticket, const std::string &nonce, const std::string &msg);

#endif
