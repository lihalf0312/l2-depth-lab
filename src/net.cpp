#include "net.hpp"
#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <openssl/ssl.h>

namespace wire {
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using asio::ip::tcp;
using asio::use_awaitable;
using TLS = asio::ssl::stream<tcp::socket>;
struct Connection::Impl {
    tcp::resolver wresolve, hresolve;
    ws::stream<TLS> stream;
    TLS rest;
    bool cancelled = false;
    Impl(asio::io_context& io, asio::ssl::context& ssl)
        : wresolve(io), hresolve(io), stream(io,ssl), rest(io,ssl) {}
};
Connection::Connection(asio::io_context& io, asio::ssl::context& ssl)
    : p_(std::make_unique<Impl>(io,ssl)) {}
Connection::~Connection() = default;
static asio::awaitable<void> connect_tls(TLS& stream, tcp::resolver& dns, const Endpoint& ep, const bool& cancelled) {
    if (cancelled) throw std::runtime_error("connection cancelled");
    stream.set_verify_mode(asio::ssl::verify_peer);
    stream.set_verify_callback(asio::ssl::host_name_verification(ep.host));
    if (!SSL_set_tlsext_host_name(stream.native_handle(), ep.host.c_str()))
        throw std::runtime_error("cannot configure TLS server name");
    auto results = co_await dns.async_resolve(ep.host, ep.port, use_awaitable);
    if (cancelled) throw std::runtime_error("connection cancelled");
    co_await asio::async_connect(stream.next_layer(), results, use_awaitable);
    co_await stream.async_handshake(asio::ssl::stream_base::client,use_awaitable);
}
static void check_status(unsigned status) {
    auto message = "server returned HTTP " + std::to_string(status);
    if (status >= 400 && status < 500) throw AccessError(message);
    throw std::runtime_error(message);
}
asio::awaitable<void> Connection::open(const Endpoint& ep) {
    co_await connect_tls(p_->stream.next_layer(),p_->wresolve,ep,p_->cancelled);
    p_->stream.read_message_max(1024 * 1024);
    ws::response_type response;
    boost::system::error_code ec;
    auto authority = ep.host + ":" + ep.port;
    co_await p_->stream.async_handshake(response,authority,"/public/stream?streams=btcusdt@depth",
                                         asio::redirect_error(use_awaitable,ec));
    if (ec) {
        if (ec == ws::error::upgrade_declined && response.result_int() >= 300)
            check_status(response.result_int());
        throw boost::system::system_error(ec);
    }
}
asio::awaitable<std::string> Connection::next() {
    beast::flat_buffer b;
    co_await p_->stream.async_read(b,use_awaitable);
    if (!p_->stream.got_text()) throw std::runtime_error("binary depth frame");
    co_return beast::buffers_to_string(b.data());
}
asio::awaitable<std::string> Connection::snapshot(const Endpoint& ep) {
    co_await connect_tls(p_->rest,p_->hresolve,ep,p_->cancelled);
    http::request<http::empty_body> request{http::verb::get,"/fapi/v1/depth?symbol=BTCUSDT&limit=1000",11};
    request.set(http::field::host,ep.host + ":" + ep.port);
    request.set(http::field::connection,"close");
    co_await http::async_write(p_->rest,request,use_awaitable);
    beast::flat_buffer b;
    http::response_parser<http::string_body> response;
    response.body_limit(1024 * 1024);
    co_await http::async_read(p_->rest,b,response,use_awaitable);
    if (response.get().result() != http::status::ok) check_status(response.get().result_int());
    boost::system::error_code ignored;
    p_->rest.next_layer().close(ignored);
    co_return std::move(response.get().body());
}
void Connection::cancel() {
    p_->cancelled = true;
    p_->wresolve.cancel();
    p_->hresolve.cancel();
    boost::system::error_code ignored;
    beast::get_lowest_layer(p_->stream).close(ignored);
    p_->rest.next_layer().close(ignored);
}
}
