#pragma once
#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>
#include <memory>
#include <stdexcept>
#include <string>

namespace wire {
namespace asio = boost::asio;
struct Endpoint { std::string host, port; };
struct AccessError : std::runtime_error { using std::runtime_error::runtime_error; };
class Connection {
public:
    Connection(asio::io_context&, asio::ssl::context&);
    ~Connection();
    asio::awaitable<void> open(const Endpoint&);
    asio::awaitable<std::string> next();
    asio::awaitable<std::string> snapshot(const Endpoint&);
    void cancel();
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};
}
