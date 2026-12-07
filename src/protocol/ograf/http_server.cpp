/*
 * Copyright (c) 2026 CasparCG contributors
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "http_server.h"

#include "router.h"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/write.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <future>
#include <numeric>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace caspar::protocol::ograf {

namespace asio  = boost::asio;
namespace beast = boost::beast;
namespace http  = beast::http;
using tcp       = asio::ip::tcp;

namespace {

constexpr std::uint64_t max_request_body_bytes = 4U * 1024U * 1024U;

class request_workers
{
  public:
    request_workers(asio::io_context& io, router& request_router)
        : io_(io)
        , router_(request_router)
    {
    }

    void submit(api_request request, std::function<void(api_response)> reply)
    {
        // Preflight only validates the target and never invokes the service.
        if (request.method == "OPTIONS") {
            reply(router_.route(request));
            return;
        }

        const auto group = static_cast<std::size_t>(router_.classify(request));
        if (active_[group] == limits_[group]) {
            reply(make_problem_response(500, "OGraf request capacity reached. The request was not dispatched.",
                                        request.target, "urn:casparcg:ograf:request-capacity"));
            return;
        }
        ++active_[group];
        asio::post(pool_, [this, group, request = std::move(request), reply = std::move(reply)]() mutable {
            auto result = router_.route(request);
            asio::post(io_, [this, group, result = std::move(result), reply = std::move(reply)]() mutable {
                --active_[group];
                reply(std::move(result));
            });
        });
    }

    void join() { pool_.join(); }

  private:
    // Indexed by request_class. The pool has room for every admitted request,
    // including Stop and Clear while all normal actions are waiting on CEF.
    static constexpr std::array<std::size_t, 5> limits_{4, 1, 1, 1, 8};
    std::array<std::size_t, limits_.size()>     active_{};
    asio::io_context& io_;
    router&           router_;
    asio::thread_pool pool_{std::accumulate(limits_.begin(), limits_.end(), std::size_t{0})};
};

class http_session final : public std::enable_shared_from_this<http_session>
{
  public:
    http_session(tcp::socket socket, request_workers& workers, const std::vector<std::string>& allowed_origins,
                 std::chrono::milliseconds socket_timeout,
                 std::function<void(http_session*)> finished)
        : stream_(std::move(socket))
        , workers_(workers)
        , allowed_origins_(allowed_origins)
        , socket_timeout_(socket_timeout)
        , finished_(std::move(finished))
    {
        parser_.body_limit(max_request_body_bytes);
    }

    void run()
    {
        stream_.expires_after(socket_timeout_);
        http::async_read(stream_,
                         buffer_,
                         parser_,
                         [self = shared_from_this()](const boost::system::error_code& error, const std::size_t) {
                             self->on_read(error);
                         });
    }

    void stop_reading()
    {
        if (reading_) {
            close();
        }
    }

    void close()
    {
        boost::system::error_code ignored;
        stream_.socket().close(ignored);
    }

  private:
    void on_read(const boost::system::error_code& error)
    {
        reading_ = false;
        stream_.expires_never();
        if (!stream_.socket().is_open()) {
            finished_(this);
            return;
        }
        const auto& headers = parser_.get();
        if (headers.count(http::field::origin) != 0) {
            const std::string origin(headers[http::field::origin]);
            if (headers.count(http::field::origin) != 1 || origin.empty() || origin == "null" ||
                std::ranges::find(allowed_origins_, origin) == allowed_origins_.end()) {
                send_response(make_problem_response(403, "Browser origin is not allowed",
                    std::string(headers.target())), headers.version() == 0 ? 11 : headers.version());
                return;
            }
            allowed_origin_ = origin;
        }
        if (error == http::error::body_limit) {
            const auto& request = parser_.get();
            send_response(
                make_problem_response(
                    413,
                    "Request body exceeds the 4194304 byte limit",
                    std::string(request.target())),
                request.version() == 0 ? 11 : request.version());
            return;
        }
        if (error) {
            finished_(this);
            return;
        }

        auto request = parser_.release();
        if (request.count(http::field::if_match) > 1) {
            send_response(make_problem_response(400, "Send only one If-Match header", std::string(request.target())),
                          request.version());
            return;
        }
        api_request route_request{
            std::string(request.method_string()), std::string(request.target()), std::move(request.body())};
        if (const auto condition = request.find(http::field::if_match); condition != request.end()) {
            route_request.if_match = std::string(condition->value());
        }
        workers_.submit(std::move(route_request), [self = shared_from_this(), version = request.version()](api_response result) {
            self->send_response(std::move(result), version);
        });
    }

    void send_response(api_response api_result, const unsigned int version)
    {
        response_.version(version);
        response_.result(static_cast<http::status>(api_result.status));
        response_.keep_alive(false);
        response_.set(http::field::server, "CasparCG OGraf");
        if (!api_result.content_type.empty()) {
            response_.set(http::field::content_type, api_result.content_type);
        }
        for (const auto& [name, value] : api_result.headers) {
            response_.set(name, value);
        }
        response_.set(http::field::vary, "Origin");
        if (!allowed_origin_.empty()) {
            response_.set(http::field::access_control_allow_origin, allowed_origin_);
            response_.set(http::field::access_control_allow_headers, "Content-Type, If-Match");
            response_.set(http::field::access_control_expose_headers, "ETag");
            response_.set(http::field::access_control_allow_methods, "GET, POST, PUT, DELETE, OPTIONS");
        }
        response_.body() = std::move(api_result.body);
        response_.prepare_payload();

        stream_.expires_after(socket_timeout_);
        http::async_write(
            stream_, response_, [self = shared_from_this()](const boost::system::error_code&, const std::size_t) {
                boost::system::error_code ignored;
                self->stream_.socket().shutdown(tcp::socket::shutdown_send, ignored);
                self->finished_(self.get());
            });
    }

    beast::tcp_stream                       stream_;
    beast::flat_buffer                      buffer_;
    http::request_parser<http::string_body> parser_;
    http::response<http::string_body>       response_;
    request_workers&                        workers_;
    const std::vector<std::string>&         allowed_origins_;
    std::chrono::milliseconds              socket_timeout_;
    std::string                             allowed_origin_;
    std::function<void(http_session*)>      finished_;
    bool                                    reading_ = true;
};

asio::ip::address listener_address(const std::string& host)
{
    if (host == "localhost") {
        return asio::ip::make_address("127.0.0.1");
    }

    boost::system::error_code error;
    auto                      address = asio::ip::make_address(host, error);
    if (error) {
        throw std::invalid_argument("Invalid OGraf server host '" + host + "': " + error.message());
    }
    return address;
}

} // namespace

class http_server::impl
{
  public:
    impl(router& request_router, http_server_config config)
        : address_(listener_address(config.host))
        , acceptor_(context_)
        , allowed_origins_(std::move(config.allowed_origins))
        , max_sessions_(config.max_sessions)
        , socket_timeout_(config.socket_timeout)
        , socket_send_buffer_bytes_(config.socket_send_buffer_bytes)
        , workers_(context_, request_router)
    {
        if (max_sessions_ == 0 || socket_timeout_ <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("OGraf HTTP requires positive session and timeout limits");
        }
        boost::system::error_code error;
        const tcp::endpoint       endpoint(address_, config.port);

        acceptor_.open(endpoint.protocol(), error);
        throw_on_error(error, "open");
        acceptor_.set_option(asio::socket_base::reuse_address(true), error);
        throw_on_error(error, "set reuse address");
        acceptor_.bind(endpoint, error);
        throw_on_error(error, "bind");
        acceptor_.listen(asio::socket_base::max_listen_connections, error);
        throw_on_error(error, "listen");

        port_ = acceptor_.local_endpoint().port();
        accept();
        io_thread_ = std::thread([this] { context_.run(); });
    }

    ~impl()
    {
        std::promise<void> admissions_closed;
        auto closed = admissions_closed.get_future();
        asio::post(context_, [this, &admissions_closed] {
            boost::system::error_code ignored;
            acceptor_.close(ignored);
            for (auto* session : sessions_) session->stop_reading();
            admissions_closed.set_value();
        });
        closed.get();
        workers_.join();

        // Already admitted operations have posted their individual results. Give
        // their writes time to finish even if some clients have stopped reading.
        asio::post(context_, [this] {
            if (!sessions_.empty()) {
                write_deadline_.expires_after(std::chrono::seconds(2));
                write_deadline_.async_wait([this](const boost::system::error_code& error) {
                    if (!error) {
                        for (auto* session : sessions_) session->close();
                    }
                });
            }
            work_.reset();
        });
        io_thread_.join();
    }

    std::uint16_t port() const noexcept { return port_; }
    bool          is_local() const noexcept { return address_.is_loopback(); }

  private:
    static void throw_on_error(const boost::system::error_code& error, const char* operation)
    {
        if (error) {
            throw std::runtime_error(std::string("Failed to ") + operation +
                                     " OGraf HTTP listener: " + error.message());
        }
    }

    void accept()
    {
        acceptor_.async_accept([this](const boost::system::error_code& error, tcp::socket socket) {
            if (!error && acceptor_.is_open() && sessions_.size() < max_sessions_) {
                boost::system::error_code option_error;
                if (socket_send_buffer_bytes_) {
                    socket.set_option(asio::socket_base::send_buffer_size(*socket_send_buffer_bytes_), option_error);
                }
                if (!option_error) {
                    auto session = std::make_shared<http_session>(std::move(socket), workers_, allowed_origins_, socket_timeout_,
                        [this](http_session* finished) {
                            sessions_.erase(finished);
                            if (sessions_.empty()) write_deadline_.cancel();
                        });
                    sessions_.insert(session.get());
                    session->run();
                }
            }
            if (acceptor_.is_open()) {
                accept();
            }
        });
    }

    asio::io_context               context_{1};
    asio::executor_work_guard<asio::io_context::executor_type> work_ = asio::make_work_guard(context_);
    asio::steady_timer             write_deadline_{context_};
    asio::ip::address              address_;
    tcp::acceptor                  acceptor_;
    const std::vector<std::string> allowed_origins_;
    const std::size_t              max_sessions_;
    const std::chrono::milliseconds socket_timeout_;
    const std::optional<int>       socket_send_buffer_bytes_;
    request_workers                workers_;
    // Accessed on the I/O thread. Each session is owned by its read, route or write completion.
    std::set<http_session*>        sessions_;
    std::thread                    io_thread_;
    std::uint16_t                  port_{};
};

http_server::http_server(router& request_router, http_server_config config)
    : impl_(std::make_unique<impl>(request_router, std::move(config)))
{
}

http_server::~http_server() = default;

std::uint16_t http_server::port() const noexcept { return impl_->port(); }
bool          http_server::is_local() const noexcept { return impl_->is_local(); }

} // namespace caspar::protocol::ograf
