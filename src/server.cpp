#include "sioxx/server.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include "json_parser.hpp"
#include "msgpack_parser.hpp"
#include "polling_protocol.hpp"

namespace sioxx::detail
{

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = net::ip::tcp;
using clock = std::chrono::steady_clock;
using strand = net::strand<net::io_context::executor_type>;
using namespace std::chrono_literals;

namespace
{
constexpr std::size_t max_payload = 1'000'000;
constexpr std::size_t max_connections = 192;
constexpr std::size_t max_sessions = 64;
constexpr std::size_t max_queue_bytes = 4 * max_payload;
constexpr std::size_t max_queue_frames = 512;
constexpr std::size_t max_pending_acks = 128;
constexpr auto http_timeout = 10s;
constexpr auto join_timeout = 45s;
constexpr auto ping_interval = 25s;
constexpr auto ping_timeout = 20s;
constexpr char record_separator = '\x1e';

std::string new_id()
{
  unsigned char bytes[16];
  if (RAND_bytes(bytes, sizeof(bytes)) != 1)
    throw std::runtime_error("sioxx: could not generate a session ID");
  constexpr char digits[] = "0123456789abcdef";
  std::string id;
  id.reserve(2 * sizeof(bytes));
  for (auto byte : bytes)
  {
    id.push_back(digits[byte >> 4]);
    id.push_back(digits[byte & 0x0f]);
  }
  return id;
}

bool valid_namespace(const std::string& nsp)
{
  return !nsp.empty() && nsp.front() == '/' &&
         std::none_of(nsp.begin(), nsp.end(), [](unsigned char c)
                      { return c == ',' || c < 0x20 || c == 0x7f; });
}

bool valid_event(const std::string& event)
{
  return !event.empty() && event != "connect" && event != "connect_error" &&
         event != "disconnect" && event != "disconnecting" &&
         event != "newListener" && event != "removeListener";
}

message event_args(const std::string& event, const message& data)
{
  if (!valid_event(event))
    throw std::invalid_argument("sioxx: empty or reserved event name");
  auto args = make_args(event);
  if (data.is_array())
    for (const auto& value : data) args.push_back(value);
  else if (!data.is_null())
    args.push_back(data);
  return args;
}

message ack_args(message data)
{
  if (data.is_array()) return data;
  if (data.is_null()) return make_args();
  return make_args(std::move(data));
}

template <typename Callback, typename... Args>
bool invoke_callback(const Callback& callback, Args&&... args)
{
  if (!callback) return true;
  try
  {
    callback(std::forward<Args>(args)...);
    return true;
  }
  catch (...)
  {
    return false;
  }
}

struct wire_frame
{
  std::string payload;
  bool binary = false;
};

struct request_query
{
  std::string_view transport;
  std::string_view sid;
};

std::optional<request_query> parse_target(beast::string_view target)
{
  std::string_view query{target.data(), target.size()};
  const auto separator = query.find('?');
  if (query.substr(0, separator) != "/socket.io/" ||
      separator == std::string_view::npos)
    return std::nullopt;
  query.remove_prefix(separator + 1);

  std::optional<std::string_view> eio, transport, sid;
  while (!query.empty())
  {
    const auto end = query.find('&');
    const auto field = query.substr(0, end);
    const auto equals = field.find('=');
    const auto key = field.substr(0, equals);
    auto* value = key == "EIO"         ? &eio
                  : key == "transport" ? &transport
                  : key == "sid"       ? &sid
                                       : nullptr;
    if (value)
    {
      if (*value || equals == std::string_view::npos ||
          equals + 1 == field.size())
        return std::nullopt;
      *value = field.substr(equals + 1);
    }
    query.remove_prefix(end == std::string_view::npos ? query.size() : end + 1);
  }
  if (eio != "4" || (transport != "polling" && transport != "websocket"))
    return std::nullopt;
  return request_query{*transport, sid.value_or(std::string_view{})};
}

}  // namespace

class server_connection;

class server_impl : public std::enable_shared_from_this<server_impl>
{
 public:
  server_impl(net::io_context* context, server_options options);
  std::uint16_t listen(const std::string& address, std::uint16_t port);
  void close();
  void sync_close();
  void on_connection(const std::string& nsp,
                     server::connection_listener handler);

  template <typename Task> bool submit(Task task)
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (closing_) return false;
    net::post(strand_, std::move(task));
    return true;
  }

  const server::connection_listener* find_namespace(
    const std::string& nsp) const;
  std::shared_ptr<server_session> create_session(bool polling);
  std::shared_ptr<server_session> find_session(std::string_view sid);
  void remove_session(const std::string& sid) { sessions_.erase(sid); }
  void remove_connection(const std::shared_ptr<server_connection>& conn)
  {
    connections_.erase(conn);
  }

 private:
  void accept();
  void shutdown();

  std::unique_ptr<net::io_context> owned_context_;
  strand strand_;
  tcp::acceptor acceptor_;
  parser_kind parser_;
  std::mutex lifecycle_mutex_;
  std::mutex join_mutex_;
  std::thread worker_;
  bool started_ = false;
  bool closing_ = false;
  std::map<std::string, server::connection_listener> namespaces_{{"/", {}}};
  std::map<std::string, std::shared_ptr<server_session>, std::less<>> sessions_;
  std::set<std::shared_ptr<server_connection>> connections_;
};

struct server_socket_impl
{
  server_socket_impl(std::weak_ptr<server_impl> owner_,
                     std::weak_ptr<server_session> session_, std::string nsp_,
                     std::string id_)
      : owner(std::move(owner_)),
        session(std::move(session_)),
        nsp(std::move(nsp_)),
        id(std::move(id_))
  {
  }

  template <typename Task> bool submit(Task task) const
  {
    if (!connected) return false;
    // Keep the I/O context alive any time an application thread owns a session.
    const auto server = owner.lock();
    if (!server) return false;
    const auto current = session.lock();
    if (!current) return false;
    return server->submit([current, task = std::move(task)]() mutable
                          { task(*current); });
  }

  std::weak_ptr<server_impl> owner;
  std::weak_ptr<server_session> session;
  const std::string nsp;
  const std::string id;
  std::atomic<bool> connected{true};
  std::map<std::string, server_socket::event_listener> listeners;
  server_socket::disconnect_listener on_disconnect;
};

class server_session : public std::enable_shared_from_this<server_session>
{
 public:
  server_session(const std::shared_ptr<server_impl>& server,
                 const strand& executor, parser_kind parser, bool polling)
      : server_(server),
        sid_(new_id()),
        parser_(parser),
        polling_(polling),
        heartbeat_(executor),
        first_join_(executor)
  {
  }

  const std::string& sid() const { return sid_; }
  bool polling() const { return polling_; }
  void start();
  void attach_websocket(const std::shared_ptr<server_connection>& conn)
  {
    ws_ = conn;
  }
  bool attach_poll(const std::shared_ptr<server_connection>& conn);
  bool attach_post(const std::shared_ptr<server_connection>& conn);
  void release_post(const server_connection& conn);
  void connection_closed(const server_connection& conn);
  void receive(std::string frame, bool binary);
  void receive_polling(std::string_view body);
  void end(const std::string& reason, bool notify_poll = true);
  void pump();
  void reply(const std::shared_ptr<server_socket_impl>& peer, int id,
             message data);
  void disconnect(const std::shared_ptr<server_socket_impl>& peer);
  void emit(const std::shared_ptr<server_socket_impl>& peer, packet pkt,
            clock::time_point deadline, server_socket::ack_callback callback);

 private:
  struct pending_ack
  {
    net::steady_timer timer;
    std::shared_ptr<server_socket_impl> peer;
    server_socket::ack_callback callback;
  };

  void schedule_ping();
  bool enqueue(wire_frame frame);
  bool send_packet(const packet& pkt);
  void dispatch(packet pkt);
  void join(const std::string& nsp);
  void remove_peer(const std::shared_ptr<server_socket_impl>& peer,
                   const std::string& reason);
  void complete_ack(int id, server_socket::ack_status status,
                    message data = {});

  std::weak_ptr<server_impl> server_;
  const std::string sid_;
  const parser_kind parser_;
  const bool polling_;
  json_parser json_parser_;
  msgpack_parser msgpack_parser_;
  net::steady_timer heartbeat_;
  net::steady_timer first_join_;
  bool awaiting_pong_ = false;
  bool joined_namespace_ = false;
  bool closed_ = false;
  std::weak_ptr<server_connection> ws_;
  std::weak_ptr<server_connection> poll_;
  std::weak_ptr<server_connection> post_;
  std::map<std::string, std::shared_ptr<server_socket_impl>> peers_;
  std::map<int, pending_ack> pending_acks_;
  // An ID cannot be reused when the same namespace reconnects on this session.
  std::uint64_t next_ack_id_ = 0;
  std::deque<wire_frame> queue_;
  std::size_t queued_bytes_ = 0;
};

class server_connection : public std::enable_shared_from_this<server_connection>
{
 public:
  server_connection(const std::shared_ptr<server_impl>& server,
                    tcp::socket socket)
      : server_(server), stream_(std::move(socket))
  {
    request_.header_limit(8192);
    request_.body_limit(max_payload);
  }

  void start();
  void close();
  void send_http(http::status status, std::string body);
  bool websocket_idle() const { return ws_ && !writing_ && !closed_; }
  void write_websocket(wire_frame frame);
  void hold_poll();

 private:
  friend class server_session;
  void handle_header();
  void read_post(const std::shared_ptr<server_session>& session);
  void upgrade(const std::shared_ptr<server_session>& session);
  void read_websocket();

  std::weak_ptr<server_impl> server_;
  beast::tcp_stream stream_;
  std::optional<websocket::stream<beast::tcp_stream>> ws_;
  beast::flat_buffer http_buffer_{16 * 1024};
  beast::flat_buffer ws_buffer_{max_payload};
  http::request_parser<http::string_body> request_;
  std::weak_ptr<server_session> session_;
  char poll_probe_{};
  bool holding_poll_ = false;
  bool writing_ = false;
  bool closed_ = false;
};

server_impl::server_impl(net::io_context* context, server_options options)
    : owned_context_(context ? nullptr : std::make_unique<net::io_context>()),
      strand_(net::make_strand(context ? *context : *owned_context_)),
      acceptor_(strand_),
      parser_(options.parser)
{
  if (parser_ != parser_kind::json && parser_ != parser_kind::msgpack)
    throw std::invalid_argument("sioxx: invalid server parser");
}

void server_impl::on_connection(const std::string& nsp,
                                server::connection_listener handler)
{
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (started_ || closing_)
    throw std::logic_error("sioxx: register namespaces before listening");
  if (!valid_namespace(nsp))
    throw std::invalid_argument("sioxx: invalid namespace");
  namespaces_[nsp] = std::move(handler);
}

std::uint16_t server_impl::listen(const std::string& address,
                                  std::uint16_t port)
{
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (started_ || closing_)
    throw std::logic_error("sioxx: server can listen once");

  const tcp::endpoint endpoint(net::ip::make_address(address), port);
  try
  {
    acceptor_.open(endpoint.protocol());
    acceptor_.bind(endpoint);
    acceptor_.listen(net::socket_base::max_listen_connections);
    const auto bound_port = acceptor_.local_endpoint().port();
    // The accept itself keeps the managed context alive between connections.
    accept();
    if (owned_context_)
      worker_ = std::thread([this] { owned_context_->run(); });
    started_ = true;
    return bound_port;
  }
  catch (...)
  {
    beast::error_code ignored;
    acceptor_.close(ignored);
    throw;
  }
}

void server_impl::accept()
{
  acceptor_.async_accept(
    [weak = weak_from_this()](beast::error_code ec, tcp::socket socket)
    {
      const auto self = weak.lock();
      if (!self || ec == net::error::operation_aborted ||
          !self->acceptor_.is_open())
        return;
      if (!ec && self->connections_.size() < max_connections)
      {
        auto conn =
          std::make_shared<server_connection>(self, std::move(socket));
        self->connections_.insert(conn);
        conn->start();
      }
      self->accept();
    });
}

void server_impl::close()
{
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (closing_) return;
  closing_ = true;
  if (started_)
    net::post(strand_, [self = shared_from_this()] { self->shutdown(); });
}

void server_impl::sync_close()
{
  close();
  if (!owned_context_ || strand_.running_in_this_thread()) return;
  std::lock_guard<std::mutex> lock(join_mutex_);
  if (worker_.joinable()) worker_.join();
}

void server_impl::shutdown()
{
  beast::error_code ignored;
  acceptor_.close(ignored);
  while (!sessions_.empty())
  {
    auto session = sessions_.begin()->second;
    session->end("server shutdown", false);
  }
  while (!connections_.empty())
  {
    auto conn = *connections_.begin();
    conn->close();
  }
}

const server::connection_listener* server_impl::find_namespace(
  const std::string& nsp) const
{
  const auto found = namespaces_.find(nsp);
  return found == namespaces_.end() ? nullptr : &found->second;
}

std::shared_ptr<server_session> server_impl::create_session(bool polling)
{
  if (sessions_.size() >= max_sessions) return {};
  try
  {
    auto session = std::make_shared<server_session>(shared_from_this(), strand_,
                                                    parser_, polling);
    if (sessions_.emplace(session->sid(), session).second) return session;
  }
  catch (const std::runtime_error&)
  {
  }
  return {};
}

std::shared_ptr<server_session> server_impl::find_session(std::string_view sid)
{
  const auto found = sessions_.find(sid);
  return found == sessions_.end() ? nullptr : found->second;
}

void server_connection::start()
{
  stream_.expires_after(http_timeout);
  http::async_read_header(
    stream_, http_buffer_, request_,
    [self = shared_from_this()](beast::error_code ec, std::size_t)
    {
      if (ec == http::error::header_limit)
        self->send_http(http::status::request_header_fields_too_large, "");
      else if (ec == http::error::body_limit)
        self->send_http(http::status::payload_too_large, "");
      else if (ec)
        self->close();
      else
        self->handle_header();
    });
}

void server_connection::handle_header()
{
  const auto owner = server_.lock();
  if (closed_ || !owner) return;
  const auto& req = request_.get();
  const auto query = parse_target(req.target());
  if (!query)
    return send_http(http::status::bad_request, "invalid Engine.IO endpoint");

  const auto host = req[http::field::host];
  if (host.empty() || req.count(http::field::host) != 1)
    return send_http(http::status::bad_request, "invalid Host");
  if (req.count(http::field::origin) != 0)
  {
    const std::string authority(host.data(), host.size());
    const auto origin = req[http::field::origin];
    if (req.count(http::field::origin) != 1 ||
        (!beast::iequals(origin, "http://" + authority) &&
         !beast::iequals(origin, "https://" + authority)))
      return send_http(http::status::forbidden, "cross-origin request");
  }

  if (query->transport == "websocket")
  {
    if (!query->sid.empty() || !websocket::is_upgrade(req) ||
        !request_.is_done() || http_buffer_.size() != 0)
      return send_http(http::status::bad_request, "invalid WebSocket upgrade");
    auto session = owner->create_session(false);
    if (!session)
      return send_http(http::status::service_unavailable, "session limit");
    return upgrade(session);
  }

  if (req.method() == http::verb::get && request_.is_done())
  {
    const auto session = query->sid.empty() ? owner->create_session(true)
                                            : owner->find_session(query->sid);
    if (!session)
      return send_http(query->sid.empty() ? http::status::service_unavailable
                                          : http::status::bad_request,
                       "polling session unavailable");
    if (!session->polling())
      return send_http(http::status::bad_request, "invalid polling transport");
    if (!session->attach_poll(shared_from_this()))
      return send_http(http::status::bad_request, "overlapping polling GET");
    if (query->sid.empty()) session->start();
    return;
  }

  if (req.method() == http::verb::post && !query->sid.empty())
  {
    const auto session = owner->find_session(query->sid);
    if (!session || !session->polling())
      return send_http(http::status::bad_request, "invalid polling session");
    if (!session->attach_post(shared_from_this()))
      return send_http(http::status::bad_request, "overlapping polling POST");
    return read_post(session);
  }

  send_http(http::status::bad_request, "invalid polling request");
}

void server_connection::read_post(
  const std::shared_ptr<server_session>& session)
{
  session_ = session;
  stream_.expires_after(http_timeout);
  http::async_read(
    stream_, http_buffer_, request_,
    [self = shared_from_this(), session](beast::error_code ec, std::size_t)
    {
      if (self->closed_) return;
      session->release_post(*self);
      if (ec)
      {
        session->end("polling request failed");
        if (ec == beast::error::timeout) return self->close();
        return self->send_http(ec == http::error::body_limit
                                 ? http::status::payload_too_large
                                 : http::status::bad_request,
                               "");
      }
      session->receive_polling(self->request_.get().body());
      self->send_http(http::status::ok, "ok");
    });
}

void server_connection::send_http(http::status status, std::string body)
{
  if (closed_) return;
  holding_poll_ = false;
  stream_.expires_after(http_timeout);
  auto response =
    std::make_shared<http::response<http::string_body>>(status, 11);
  response->set(http::field::content_type, "text/plain; charset=UTF-8");
  response->set(http::field::cache_control, "no-store");
  response->keep_alive(false);
  response->body() = std::move(body);
  response->prepare_payload();
  http::async_write(stream_, *response,
                    [self = shared_from_this(), response](
                      beast::error_code, std::size_t) { self->close(); });
}

void server_connection::hold_poll()
{
  holding_poll_ = true;
  stream_.expires_never();
  // Each HTTP connection serves one request. An early peer close abandons
  // the held poll, and bytes arriving here would be a pipelined request.
  stream_.socket().async_read_some(
    net::buffer(&poll_probe_, 1),
    [self = shared_from_this()](beast::error_code, std::size_t)
    {
      if (self->holding_poll_) self->close();
    });
}

void server_connection::upgrade(const std::shared_ptr<server_session>& session)
{
  session_ = session;
  session->attach_websocket(shared_from_this());
  stream_.expires_never();
  ws_.emplace(std::move(stream_));
  ws_->set_option(websocket::stream_base::timeout{
    http_timeout, websocket::stream_base::none(), false});
  ws_->read_message_max(max_payload);
  ws_->async_accept(request_.get(),
                    [self = shared_from_this(), session](beast::error_code ec)
                    {
                      if (ec || self->closed_) return self->close();
                      session->start();
                      self->read_websocket();
                    });
}

void server_connection::read_websocket()
{
  if (closed_) return;
  ws_->async_read(
    ws_buffer_,
    [self = shared_from_this()](beast::error_code ec, std::size_t n)
    {
      if (ec || self->closed_) return self->close();
      auto payload = beast::buffers_to_string(self->ws_buffer_.data());
      self->ws_buffer_.consume(n);
      const auto session = self->session_.lock();
      if (!session) return self->close();
      session->receive(std::move(payload), self->ws_->got_binary());
      self->read_websocket();
    });
}

void server_connection::write_websocket(wire_frame frame)
{
  writing_ = true;
  ws_->binary(frame.binary);
  auto payload = std::make_shared<std::string>(std::move(frame.payload));
  ws_->async_write(
    net::buffer(*payload),
    [self = shared_from_this(), payload](beast::error_code ec, std::size_t)
    {
      self->writing_ = false;
      if (ec || self->closed_) return self->close();
      if (const auto session = self->session_.lock()) session->pump();
    });
}

void server_connection::close()
{
  if (closed_) return;
  closed_ = true;
  holding_poll_ = false;
  auto& socket = ws_ ? ws_->next_layer().socket() : stream_.socket();
  beast::error_code ignored;
  socket.shutdown(tcp::socket::shutdown_both, ignored);
  socket.close(ignored);
  if (const auto owner = server_.lock())
    owner->remove_connection(shared_from_this());
  if (const auto session = session_.lock()) session->connection_closed(*this);
}

void server_session::start()
{
  try
  {
    enqueue({"0" + json{{"sid", sid_},
                        {"upgrades", json::array()},
                        {"pingInterval", ping_interval / 1ms},
                        {"pingTimeout", ping_timeout / 1ms},
                        {"maxPayload", max_payload}}
                     .dump()});
    pump();
    schedule_ping();
    first_join_.expires_after(join_timeout);
    first_join_.async_wait(
      [weak = weak_from_this()](beast::error_code ec)
      {
        if (!ec)
          if (const auto self = weak.lock())
            self->end("namespace join timeout");
      });
  }
  catch (const std::exception&)
  {
    end("could not open Engine.IO session");
  }
}

void server_session::schedule_ping()
{
  heartbeat_.expires_after(ping_interval);
  heartbeat_.async_wait(
    [weak = weak_from_this()](beast::error_code ec)
    {
      const auto self = weak.lock();
      if (ec || !self || self->closed_) return;
      if (!self->enqueue({"2"})) return self->end("send queue limit");
      self->awaiting_pong_ = true;
      self->pump();
      self->heartbeat_.expires_after(ping_timeout);
      self->heartbeat_.async_wait(
        [weak](beast::error_code wait_ec)
        {
          if (!wait_ec)
            if (const auto session = weak.lock()) session->end("ping timeout");
        });
    });
}

bool server_session::attach_poll(const std::shared_ptr<server_connection>& conn)
{
  if (!poll_.expired())
  {
    end("overlapping polling GET");
    return false;
  }
  poll_ = conn;
  // The connection also needs to notify the session if the GET goes away.
  conn->session_ = shared_from_this();
  if (queue_.empty())
    conn->hold_poll();
  else
    pump();
  return true;
}

bool server_session::attach_post(const std::shared_ptr<server_connection>& conn)
{
  if (!post_.expired())
  {
    end("overlapping polling POST");
    return false;
  }
  post_ = conn;
  return true;
}

void server_session::release_post(const server_connection& conn)
{
  if (post_.lock().get() == &conn) post_.reset();
}

void server_session::connection_closed(const server_connection& conn)
{
  if (closed_) return;
  if (ws_.lock().get() == &conn || poll_.lock().get() == &conn ||
      post_.lock().get() == &conn)
    end("transport close", false);
}

bool server_session::enqueue(wire_frame frame)
{
  const auto size = frame.payload.size() + 1;
  if (frame.payload.size() > max_payload ||
      size > max_queue_bytes - queued_bytes_ ||
      queue_.size() >= max_queue_frames)
    return false;
  queued_bytes_ += size;
  queue_.push_back(std::move(frame));
  return true;
}

void server_session::pump()
{
  if (closed_ || queue_.empty()) return;

  if (!polling_)
  {
    const auto conn = ws_.lock();
    if (!conn || !conn->websocket_idle()) return;
    auto frame = std::move(queue_.front());
    queue_.pop_front();
    queued_bytes_ -= frame.payload.size() + 1;
    conn->write_websocket(std::move(frame));
    return;
  }

  const auto conn = poll_.lock();
  if (!conn) return;
  poll_.reset();
  std::string body;
  while (!queue_.empty())
  {
    const auto& payload = queue_.front().payload;
    const std::size_t sep = body.empty() ? 0 : 1;
    if (body.size() + sep + payload.size() > max_payload) break;
    if (sep != 0) body.push_back(record_separator);
    body += payload;
    queued_bytes_ -= payload.size() + 1;
    queue_.pop_front();
  }
  conn->send_http(http::status::ok, std::move(body));
}

bool server_session::send_packet(const packet& pkt)
{
  if (closed_) return false;
  bool fits = true;
  const frame_writer write = [this, &fits](const std::string& data, bool binary)
  {
    if (!fits) return;
    if (binary && polling_)
      fits = enqueue({polling_encode_binary(data)});
    else if (binary)
      fits = enqueue({data, true});
    else
      fits = enqueue({"4" + data});
  };

  try
  {
    if (parser_ == parser_kind::json)
      json_parser_.encode(pkt, write);
    else
      msgpack_parser_.encode(pkt, write);
  }
  catch (const std::exception&)
  {
    end("Socket.IO encoding failed");
    return false;
  }

  // No frame from a partial packet has been handed to the transport yet.
  if (!fits)
  {
    end("send queue limit");
    return false;
  }
  pump();
  return true;
}

void server_session::receive_polling(std::string_view body)
{
  if (body.empty() || body.front() == record_separator ||
      body.back() == record_separator ||
      body.find("\x1e\x1e") != std::string_view::npos)
    return end("malformed polling payload");

  while (!body.empty() && !closed_)
  {
    const auto frame = polling_next_packet(body);
    if (frame.front() == 'b')
    {
      std::string data;
      if (!polling_decode_binary(frame, data) ||
          polling_encode_binary(data) != frame)
        return end("invalid base64 payload");
      receive(std::move(data), true);
    }
    else
      receive(std::string(frame), false);
  }
}

void server_session::receive(std::string frame, bool binary)
{
  if (closed_) return;
  if (!binary)
  {
    if (frame == "1") return end("transport close");
    if (frame == "3" && awaiting_pong_)
    {
      awaiting_pong_ = false;
      schedule_ping();
      return;
    }
    if (frame.empty() || frame.front() != '4')
      return end("invalid Engine.IO packet");
    frame.erase(0, 1);
  }

  packet pkt;
  if (parser_ == parser_kind::json)
  {
    const auto result = json_parser_.decode_packet(frame, binary, pkt, true);
    if (result == json_parser::decode_result::incomplete) return;
    if (result == json_parser::decode_result::invalid)
      return end("invalid Socket.IO JSON packet");
  }
  else if (!msgpack_parser_.decode_server(frame, binary, pkt))
    return end("invalid Socket.IO MessagePack packet");
  dispatch(std::move(pkt));
}

void server_session::dispatch(packet pkt)
{
  if (!valid_namespace(pkt.nsp)) return end("invalid namespace");

  if (pkt.type == packet_type::connect)
  {
    if (pkt.id >= 0 || (!pkt.data.is_null() && !pkt.data.is_object()) ||
        peers_.find(pkt.nsp) != peers_.end())
      return end("invalid namespace CONNECT");
    return join(pkt.nsp);
  }

  const bool ack =
    pkt.type == packet_type::ack || pkt.type == packet_type::binary_ack;
  if (ack && (pkt.id < 0 || !pkt.data.is_array()))
    return end("invalid Socket.IO ACK");
  const auto found = peers_.find(pkt.nsp);
  if (found == peers_.end())
  {
    if (ack && joined_namespace_) return;
    return end("packet for an unconnected namespace");
  }
  const auto peer = found->second;

  switch (pkt.type)
  {
  case packet_type::disconnect:
    if (pkt.id >= 0 || !pkt.data.is_null()) break;
    return remove_peer(peer, "client namespace disconnect");
  case packet_type::ack:
  case packet_type::binary_ack:
  {
    const auto pending = pending_acks_.find(pkt.id);
    if (pending != pending_acks_.end() && pending->second.peer == peer)
      complete_ack(pkt.id,
                   clock::now() < pending->second.timer.expiry()
                     ? server_socket::ack_status::acknowledged
                     : server_socket::ack_status::timeout,
                   std::move(pkt.data));
    return;
  }
  case packet_type::event:
  case packet_type::binary_event:
  {
    if (!pkt.data.is_array() || pkt.data.empty() || !pkt.data[0].is_string())
      break;
    const auto& event = pkt.data[0].get_ref<const std::string&>();
    if (!valid_event(event)) break;
    const auto listener = peer->listeners.find(event);
    if (listener == peer->listeners.end()) return;
    // A handler can replace itself while it is running.
    const auto callback = listener->second;
    pkt.data.erase(pkt.data.begin());

    server_socket::ack_reply reply;
    if (pkt.id >= 0)
    {
      reply = [weak = std::weak_ptr<server_socket_impl>(peer), id = pkt.id,
               used = std::make_shared<std::atomic<bool>>(false)](message data)
      {
        const auto socket = weak.lock();
        if (!socket || !socket->connected || used->exchange(true)) return;
        socket->submit(
          [socket, id, data = std::move(data)](server_session& session) mutable
          { session.reply(socket, id, std::move(data)); });
      };
    }
    if (!invoke_callback(callback, std::move(pkt.data), std::move(reply)))
      end("event callback failed");
    return;
  }
  default: break;
  }
  end("invalid Socket.IO packet");
}

void server_session::join(const std::string& nsp)
{
  const auto owner = server_.lock();
  if (!owner) return;
  const auto handler = owner->find_namespace(nsp);
  if (!handler)
  {
    send_packet({packet_type::connect_error, nsp, -1,
                 json{{"message", "Invalid namespace"}}});
    return;
  }

  std::shared_ptr<server_socket_impl> peer;
  try
  {
    peer = std::make_shared<server_socket_impl>(owner, weak_from_this(), nsp,
                                                new_id());
  }
  catch (const std::runtime_error&)
  {
    return end("could not generate namespace ID");
  }
  if (!send_packet({packet_type::connect, nsp, -1, json{{"sid", peer->id}}}))
    return;
  first_join_.cancel();
  joined_namespace_ = true;
  peers_.emplace(nsp, peer);
  if (*handler && !invoke_callback(*handler, std::shared_ptr<server_socket>(
                                               new server_socket(peer))))
    end("connection callback failed");
}

void server_session::reply(const std::shared_ptr<server_socket_impl>& peer,
                           int id, message data)
{
  if (peer->connected)
    send_packet({packet_type::ack, peer->nsp, id, ack_args(std::move(data))});
}

void server_session::disconnect(const std::shared_ptr<server_socket_impl>& peer)
{
  if (peer->connected && send_packet({packet_type::disconnect, peer->nsp}))
    remove_peer(peer, "server namespace disconnect");
}

void server_session::emit(const std::shared_ptr<server_socket_impl>& peer,
                          packet pkt, clock::time_point deadline,
                          server_socket::ack_callback callback)
{
  using status = server_socket::ack_status;
  if (!peer->connected)
  {
    invoke_callback(callback, status::disconnected, message{});
    return;
  }
  if (callback)
  {
    if (clock::now() >= deadline)
    {
      invoke_callback(callback, status::timeout, message{});
      return;
    }
    if (pending_acks_.size() >= max_pending_acks ||
        next_ack_id_ >
          static_cast<std::uint64_t>((std::numeric_limits<int>::max)()))
    {
      end("pending ACK limit");
      invoke_callback(callback, status::disconnected, message{});
      return;
    }
    pkt.id = static_cast<int>(next_ack_id_++);
    auto pending =
      pending_ack{net::steady_timer(heartbeat_.get_executor(), deadline), peer,
                  std::move(callback)};
    const auto found = pending_acks_.emplace(pkt.id, std::move(pending)).first;
    found->second.timer.async_wait(
      [weak = weak_from_this(), id = pkt.id](beast::error_code ec)
      {
        if (!ec)
          if (const auto self = weak.lock())
            self->complete_ack(id, status::timeout);
      });
  }
  send_packet(pkt);
}

void server_session::complete_ack(int id, server_socket::ack_status status,
                                  message data)
{
  const auto found = pending_acks_.find(id);
  if (found == pending_acks_.end()) return;
  auto callback = std::move(found->second.callback);
  pending_acks_.erase(found);
  if (status != server_socket::ack_status::acknowledged) data = nullptr;
  invoke_callback(callback, status, std::move(data));
}

void server_session::remove_peer(
  const std::shared_ptr<server_socket_impl>& peer, const std::string& reason)
{
  peer->connected = false;
  peers_.erase(peer->nsp);
  for (auto it = pending_acks_.begin(); it != pending_acks_.end();)
  {
    const auto current = it++;
    if (current->second.peer == peer)
      complete_ack(current->first, server_socket::ack_status::disconnected);
  }
  peer->listeners.clear();
  const auto callback = std::move(peer->on_disconnect);
  invoke_callback(callback, reason);
}

void server_session::end(const std::string& reason, bool notify_poll)
{
  if (closed_) return;
  closed_ = true;
  heartbeat_.cancel();
  first_join_.cancel();
  if (const auto ws = ws_.lock()) ws->close();
  if (const auto poll = poll_.lock())
  {
    if (notify_poll)
      poll->send_http(http::status::ok, "1");
    else
      poll->close();
  }
  if (const auto post = post_.lock()) post->close();
  queue_.clear();
  while (!peers_.empty())
  {
    const auto peer = peers_.begin()->second;
    remove_peer(peer, reason);
  }
  if (const auto owner = server_.lock()) owner->remove_session(sid_);
}

}  // namespace sioxx::detail

namespace sioxx
{

server_socket::server_socket(std::shared_ptr<detail::server_socket_impl> impl)
    : impl_(std::move(impl))
{
}

const std::string& server_socket::nsp() const { return impl_->nsp; }

const std::string& server_socket::id() const { return impl_->id; }

void server_socket::on(const std::string& event, event_listener listener)
{
  if (!detail::valid_event(event))
    throw std::invalid_argument("sioxx: empty or reserved event name");
  if (!impl_->connected) return;
  if (listener)
    impl_->listeners[event] = std::move(listener);
  else
    impl_->listeners.erase(event);
}

void server_socket::on_disconnect(disconnect_listener listener)
{
  if (impl_->connected) impl_->on_disconnect = std::move(listener);
}

bool server_socket::emit(const std::string& event, const message& data)
{
  auto args = detail::event_args(event, data);
  return impl_->submit(
    [peer = impl_,
     args = std::move(args)](detail::server_session& session) mutable
    {
      session.emit(peer, {packet_type::event, peer->nsp, -1, std::move(args)},
                   {}, {});
    });
}

bool server_socket::emit(const std::string& event, const message& data,
                         std::chrono::milliseconds timeout,
                         ack_callback callback)
{
  using detail::clock;
  const auto now = clock::now();
  if (timeout <= std::chrono::milliseconds::zero() || !callback)
    throw std::invalid_argument(
      "sioxx: acknowledgement requires a positive timeout and callback");
  auto args = detail::event_args(event, data);
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    (clock::time_point::max)() - now);
  const auto deadline =
    timeout >= remaining ? (clock::time_point::max)() : now + timeout;
  return impl_->submit(
    [peer = impl_, args = std::move(args), deadline,
     callback = std::move(callback)](detail::server_session& session) mutable
    {
      session.emit(peer, {packet_type::event, peer->nsp, -1, std::move(args)},
                   deadline, std::move(callback));
    });
}

void server_socket::disconnect()
{
  impl_->submit([peer = impl_](detail::server_session& session)
                { session.disconnect(peer); });
}

server::server(server_options options)
    : impl_(std::make_shared<detail::server_impl>(nullptr, options))
{
}

server::server(boost::asio::io_context& context, server_options options)
    : impl_(std::make_shared<detail::server_impl>(&context, options))
{
}

server::~server() { sync_close(); }

void server::on_connection(const std::string& nsp, connection_listener listener)
{
  impl_->on_connection(nsp, std::move(listener));
}

std::uint16_t server::listen(const std::string& address, std::uint16_t port)
{
  return impl_->listen(address, port);
}

void server::close() { impl_->close(); }

void server::sync_close() { impl_->sync_close(); }

}  // namespace sioxx
