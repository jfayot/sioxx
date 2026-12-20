#include "sioxx/client.hpp"

#include <algorithm>
#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <exception>
#include <limits>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>

#include "client_impl.hpp"
#include "engineio_url.hpp"
#include "http_polling_transport.hpp"
#include "json_parser.hpp"
#include "msgpack_parser.hpp"
#include "websocket_transport.hpp"

namespace sioxx
{

namespace
{
template <typename Transport>
std::shared_ptr<transport_base> make_configured_transport(
  const client_options& options, boost::asio::io_context* io_context)
{
  auto transport = io_context
                     ? std::make_shared<Transport>(*io_context, options.limits)
                     : std::make_shared<Transport>(options.limits);
  transport->set_verify_tls(options.verify_tls);
  if (!options.extra_headers.empty())
    transport->set_extra_headers(options.extra_headers);
  if (options.proxy)
    transport->set_proxy(options.proxy->uri, options.proxy->username,
                         options.proxy->password);
  return transport;
}

template <typename Operation>
void capture_shutdown_error(std::exception_ptr& first_error,
                            Operation&& operation)
{
  try
  {
    std::forward<Operation>(operation)();
  }
  catch (...)
  {
    if (!first_error) first_error = std::current_exception();
  }
}
}  // namespace

client_impl::client_impl(client_options&& options,
                         boost::asio::io_context* io_context)
    : options_(std::move(options)), io_context_(io_context)
{
  const auto& limits = options_.limits;
  if (limits.max_websocket_message_bytes == 0 ||
      limits.max_polling_response_body_bytes == 0 ||
      limits.max_http_response_header_bytes == 0 ||
      limits.max_polling_read_buffer_bytes == 0 ||
      limits.max_binary_packet_bytes == 0 || limits.max_binary_attachments <= 0)
    throw std::invalid_argument("sioxx: receive limits must be positive");
  if (limits.max_decode_depth == 0 || limits.max_decode_depth > 512)
    throw std::invalid_argument(
      "sioxx: max_decode_depth must be 1 through 512");

  if (options_.parser_factory)
  {
    parser_ = options_.parser_factory();
    if (!parser_)
      throw std::invalid_argument(
        "client_options::parser_factory returned null");
  }
  else if (options_.parser == parser_kind::msgpack)
  {
    parser_ = std::make_unique<msgpack_parser>(limits.max_decode_depth);
  }
  else
  {
    parser_ = std::make_unique<json_parser>(limits);
  }
}

client_impl::~client_impl() = default;

void client_impl::connect(const std::string& uri)
{
  if (intentional_close_.load()) stop_reconnect_thread();
  base_uri_ = uri;
  {
    std::lock_guard<std::mutex> lock(sockets_mutex_);
    intentional_close_ = false;
    for (auto& entry : sockets_) entry.second->resume_emissions();
  }
  using_polling_ = options_.force_http_polling;
  reconnect_attempts_used_ = 0;
  auto engineio = ensure_engineio();
  if (!engineio) return;
  engineio->open(detail::build_engineio_url(
    uri, options_.engineio_path, options_.query,
    using_polling_.load() ? "polling" : "websocket"));
}

std::shared_ptr<engineio_client> client_impl::ensure_engineio()
{
  auto engineio =
    std::make_shared<engineio_client>(options_.limits.max_decode_depth);
  if (using_polling_.load())
    engineio->set_transport(
      make_configured_transport<http_polling_transport>(options_, io_context_));
  else
    engineio->set_transport(
      make_configured_transport<websocket_transport>(options_, io_context_));
  bind_engineio_callbacks(engineio);

  std::shared_ptr<engineio_client> previous_engineio;
  {
    std::lock_guard<std::mutex> lock(engineio_mutex_);
    // Shutdown sets intentional_close_ before taking this mutex. Therefore a
    // replacement is either installed in time for close() to select it, or
    // rejected here after shutdown has started.
    if (intentional_close_.load()) return {};
    previous_engineio = std::move(engineio_);
    engineio_ = engineio;
  }
  // An old polling transport can synchronously notify its close handler from
  // destruction, so release it without holding engineio_mutex_.
  previous_engineio.reset();
  return engineio;
}

void client_impl::bind_engineio_callbacks(
  const std::shared_ptr<engineio_client>& engineio)
{
  const auto weak_self = weak_from_this();
  const std::weak_ptr<engineio_client> weak_engineio = engineio;
  engineio->on_open(
    [weak_self, weak_engineio]
    {
      if (auto self = weak_self.lock())
        self->handle_engineio_open(weak_engineio.lock());
    });
  engineio->on_close(
    [weak_self, weak_engineio](const std::string& reason)
    {
      if (auto self = weak_self.lock())
        self->handle_engineio_close(weak_engineio.lock(), reason);
    });
  engineio->on_frame(
    [weak_self, weak_engineio](const std::string& payload, bool is_binary)
    {
      if (auto self = weak_self.lock())
        self->handle_engineio_frame(weak_engineio.lock(), payload, is_binary);
    });
  engineio->on_error(
    [weak_self, weak_engineio](const std::string& msg)
    {
      if (auto self = weak_self.lock())
        self->handle_engineio_error(weak_engineio.lock(), msg);
    });
}

void client_impl::handle_engineio_open(
  const std::shared_ptr<engineio_client>& engineio)
{
  if (engineio && is_current_engineio(engineio)) on_engineio_open();
}

void client_impl::handle_engineio_close(
  const std::shared_ptr<engineio_client>& engineio, const std::string& reason)
{
  if (engineio && is_current_engineio(engineio)) on_engineio_close(reason);
}

void client_impl::handle_engineio_frame(
  const std::shared_ptr<engineio_client>& engineio, const std::string& payload,
  bool is_binary)
{
  if (engineio && is_current_engineio(engineio))
    on_engineio_frame(payload, is_binary);
}

void client_impl::handle_engineio_error(
  const std::shared_ptr<engineio_client>& engineio, const std::string& msg)
{
  if (!engineio || !is_current_engineio(engineio)) return;
  if (!using_polling_.load() && !engineio->is_open())
    activate_polling_fallback();
  if (auto handler = current_handler(on_error_)) handler(msg);
}

std::shared_ptr<engineio_client> client_impl::current_engineio()
{
  std::lock_guard<std::mutex> lock(engineio_mutex_);
  return engineio_;
}

bool client_impl::is_current_engineio(
  const std::shared_ptr<engineio_client>& engineio) const
{
  std::lock_guard<std::mutex> lock(engineio_mutex_);
  return engineio_ == engineio;
}

void client_impl::activate_polling_fallback()
{
  if (intentional_close_.load() || using_polling_.exchange(true)) return;
  if (auto handler = current_handler(on_error_))
    handler("WebSocket connection failed; switching to HTTP long-polling");
  auto engineio = ensure_engineio();
  if (engineio)
    engineio->open(detail::build_engineio_url(base_uri_, options_.engineio_path,
                                              options_.query, "polling"));
}

void client_impl::on_engineio_open()
{
  {
    // Auto-CONNECT every namespace socket that's already been requested.
    std::lock_guard<std::mutex> lock(sockets_mutex_);
    for (auto& [nsp, sock] : sockets_)
    {
      sock->connect();
    }
  }
  if (auto handler = current_handler(on_open_)) handler();
}

void client_impl::on_engineio_close(const std::string& reason)
{
  // A disconnect callback can emit on another namespace.
  const auto sockets = sockets_snapshot();
  std::vector<sioxx::socket::disconnect_listener> listeners;
  listeners.reserve(sockets.size());
  for (const auto& sock : sockets)
  {
    if (auto listener = sock->mark_disconnected())
      listeners.push_back(std::move(listener));
  }
  for (const auto& listener : listeners) listener("");
  if (auto handler = current_handler(on_close_)) handler(reason);

  if (!intentional_close_.load() && options_.reconnect_attempts > 0)
  {
    schedule_reconnect();
  }
}

void client_impl::schedule_reconnect()
{
  if (reconnect_attempts_used_ >= options_.reconnect_attempts)
  {
    if (auto handler = current_handler(on_fail_)) handler();
    return;
  }
  const auto attempt = reconnect_attempts_used_++;
  thread_local std::mt19937 jitter_engine{std::random_device{}()};
  std::uniform_real_distribution<double> jitter_distribution(0.0, 1.0);
  auto delay = reconnect_delay_for_attempt(
    options_.reconnect_delay, options_.reconnect_delay_max,
    options_.reconnect_randomization_factor, reconnect_attempts_used_,
    jitter_distribution(jitter_engine));
  if (auto handler = current_handler(on_reconnect_))
    handler(static_cast<unsigned>(attempt),
            static_cast<unsigned>(std::min<std::chrono::milliseconds::rep>(
              delay.count(), std::numeric_limits<unsigned>::max())));
  auto uri = base_uri_;
  {
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    if (intentional_close_.load()) return;
    // Reap the previous worker before replacing it. Callbacks can request
    // close() without acquiring this thread ownership mutex.
    if (reconnect_thread_.joinable()) reconnect_thread_.join();
    auto self = shared_from_this();
    reconnect_thread_ = std::thread(
      [self = std::move(self), delay, uri = std::move(uri)]
      {
        {
          std::unique_lock<std::mutex> lock(self->reconnect_wait_mutex_);
          if (self->reconnect_condition_.wait_for(
                lock, delay,
                [&self] { return self->intentional_close_.load(); }))
            return;
        }
        if (self->intentional_close_.load()) return;
        try
        {
          auto engineio = self->ensure_engineio();
          if (engineio)
          {
            if (auto handler = self->current_handler(self->on_reconnecting_))
              handler();
            if (self->intentional_close_.load()) return;
            engineio->open(detail::build_engineio_url(
              uri, self->options_.engineio_path, self->options_.query,
              self->using_polling_.load() ? "polling" : "websocket"));
          }
        }
        catch (const std::exception& error)
        {
          if (auto handler = self->current_handler(self->on_error_))
            handler(std::string("sioxx reconnect: ") + error.what());
        }
        catch (...)
        {
          if (auto handler = self->current_handler(self->on_error_))
            handler("sioxx reconnect failed");
        }
      });
  }
}

void client_impl::stop_reconnect_thread()
{
  reconnect_condition_.notify_all();
  std::thread thread_to_join;
  {
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    if (reconnect_thread_.joinable() &&
        reconnect_thread_.get_id() != std::this_thread::get_id())
    {
      thread_to_join = std::move(reconnect_thread_);
    }
  }
  if (thread_to_join.joinable()) thread_to_join.join();
}

void client_impl::on_engineio_frame(const std::string& payload, bool is_binary)
{
  packet packet;
  if (!parser_->decode(payload, is_binary, packet)) return;

  std::shared_ptr<sioxx::socket> sock;
  {
    std::lock_guard<std::mutex> lock(sockets_mutex_);
    auto it = sockets_.find(packet.nsp);
    if (it != sockets_.end()) sock = it->second;
  }

  switch (packet.type)
  {
  case packet_type::connect:
    if (sock)
    {
      sock->mark_connected(true);
    }
    break;

  case packet_type::disconnect:
    if (sock) sock->mark_connected(false);
    break;

  case packet_type::connect_error:
    if (sock) sock->dispatch_event("connect_error", packet.data);
    break;

  case packet_type::event:
  case packet_type::binary_event:
  {
    if (!sock || !packet.data.is_array() || packet.data.empty()) break;
    std::string event_name =
      packet.data.at(0).is_string() ? packet.data.at(0).get<std::string>() : "";
    json args = json::array();
    for (size_t i = 1; i < packet.data.size(); ++i)
      args.push_back(packet.data[i]);
    sock->dispatch_event(event_name, std::move(args), packet.id);
    break;
  }

  case packet_type::ack:
  case packet_type::binary_ack:
    if (sock && packet.id >= 0) sock->dispatch_ack(packet.id, packet.data);
    break;
  }
}

std::shared_ptr<sioxx::socket> client_impl::socket(const std::string& nsp,
                                                   message auth)
{
  std::string norm_nsp = nsp.empty() ? "/" : nsp;
  std::lock_guard<std::mutex> lock(sockets_mutex_);
  auto it = sockets_.find(norm_nsp);
  if (it != sockets_.end())
  {
    if (!auth.is_null()) it->second->set_auth(std::move(auth));
    return it->second;
  }

  auto sock = std::shared_ptr<sioxx::socket>(
    new sioxx::socket(weak_from_this(), norm_nsp, std::move(auth)));
  if (intentional_close_.load()) sock->cancel_pending_emissions();
  sockets_[norm_nsp] = sock;
  auto engineio = current_engineio();
  if (engineio && engineio->is_open()) sock->connect();
  return sock;
}

void client_impl::send_packet(const packet& packet)
{
  send_packet(packet, current_engineio());
}

void client_impl::send_packet(const packet& packet,
                              const std::shared_ptr<engineio_client>& engineio,
                              const std::function<bool()>& ready)
{
  if (!engineio) return;
  std::lock_guard<std::mutex> lock(send_mutex_);
  if (!ready)
  {
    parser_->encode(packet,
                    [engineio](const std::string& payload, bool is_binary)
                    { engineio->send(payload, is_binary); });
    return;
  }
  if (!ready()) return;

  // Encoding may fail or use up the deadline. Commit all encoded frames
  // together so a failed encode cannot leave partial binary attachments.
  std::vector<std::pair<std::string, bool>> frames;
  parser_->encode(packet, [&frames](const std::string& payload, bool is_binary)
                  { frames.emplace_back(payload, is_binary); });
  if (!ready()) return;
  for (const auto& [payload, is_binary] : frames)
    engineio->send(payload, is_binary);
}

void client_impl::post_retry(std::weak_ptr<sioxx::socket> target,
                             int id) noexcept
{
  try
  {
    std::lock_guard<std::mutex> lock(retry_mutex_);
    if (intentional_close_.load()) return;
    if (!retry_worker_)
      retry_worker_ = std::make_unique<boost::asio::thread_pool>(1);
    boost::asio::post(*retry_worker_,
                      [target = std::move(target), id]
                      {
                        if (auto sock = target.lock())
                          sock->send_queued_retry(id);
                      });
  }
  catch (...)
  {
    // If the worker cannot accept the job, the armed attempt still expires.
  }
}

void client_impl::stop_retry_worker()
{
  std::unique_ptr<boost::asio::thread_pool> worker;
  {
    std::lock_guard<std::mutex> lock(retry_mutex_);
    worker = std::move(retry_worker_);
  }
  if (!worker) return;
  worker->stop();
  worker->join();
}

std::vector<std::shared_ptr<sioxx::socket>> client_impl::sockets_snapshot()
{
  std::lock_guard<std::mutex> lock(sockets_mutex_);
  std::vector<std::shared_ptr<sioxx::socket>> result;
  result.reserve(sockets_.size());
  for (const auto& entry : sockets_) result.push_back(entry.second);
  return result;
}

void client_impl::close()
{
  {
    // Serialize cancellation with the reconnect worker's transition to wait.
    std::lock_guard<std::mutex> lock(reconnect_wait_mutex_);
    intentional_close_ = true;
  }
  reconnect_condition_.notify_all();
  std::exception_ptr first_error;
  for (const auto& sock : sockets_snapshot())
  {
    sock->cancel_pending_emissions();
    capture_shutdown_error(first_error,
                           [&sock]
                           {
                             if (sock->connected()) sock->disconnect();
                           });
  }
  capture_shutdown_error(first_error,
                         [this]
                         {
                           if (auto engineio = current_engineio())
                             engineio->close();
                         });
  if (first_error) std::rethrow_exception(first_error);
}

void client_impl::sync_close()
{
  // Another caller must wait even after this call takes ownership of the
  // workers.
  std::lock_guard<std::mutex> lock(sync_close_mutex_);
  std::exception_ptr first_error;
  capture_shutdown_error(first_error, [this] { close(); });
  capture_shutdown_error(first_error, [this] { stop_reconnect_thread(); });
  capture_shutdown_error(first_error, [this] { stop_retry_worker(); });
  capture_shutdown_error(first_error,
                         [this]
                         {
                           if (auto engineio = current_engineio())
                             engineio->sync_close();
                         });

  for (const auto& sock : sockets_snapshot()) sock->wait_for_timed_acks();

  if (first_error) std::rethrow_exception(first_error);
}

bool client_impl::opened() const
{
  std::lock_guard<std::mutex> lock(engineio_mutex_);
  return engineio_ && engineio_->is_open();
}

std::string client_impl::get_sessionid() const
{
  std::lock_guard<std::mutex> lock(engineio_mutex_);
  return engineio_ ? engineio_->session_id() : std::string{};
}

client::client() : client(client_options{}) {}

client::client(const client_options& options) : client(client_options(options))
{
}

client::client(client_options&& options)
    : impl_(std::make_shared<client_impl>(std::move(options)))
{
}

client::client(boost::asio::io_context& io_context)
    : client(io_context, client_options{})
{
}

client::client(boost::asio::io_context& io_context,
               const client_options& options)
    : client(io_context, client_options(options))
{
}

client::client(boost::asio::io_context& io_context, client_options&& options)
    : impl_(std::make_shared<client_impl>(std::move(options), &io_context))
{
}

client::~client()
{
  try
  {
    impl_->sync_close();
  }
  catch (...)
  {
    // Destructors cannot report shutdown errors.
  }
}

void client::connect(const std::string& uri) { impl_->connect(uri); }

void client::close() { impl_->close(); }

void client::sync_close() { impl_->sync_close(); }

bool client::opened() const { return impl_->opened(); }

std::string client::get_sessionid() const { return impl_->get_sessionid(); }

std::shared_ptr<sioxx::socket> client::socket(const std::string& nsp,
                                              message auth)
{
  return impl_->socket(nsp, std::move(auth));
}

void client::set_open_listener(std::function<void()> h)
{
  impl_->set_open_handler(std::move(h));
}

void client::set_close_listener(std::function<void(const std::string&)> h)
{
  impl_->set_close_handler(std::move(h));
}

void client::set_fail_listener(std::function<void()> h)
{
  impl_->set_fail_handler(std::move(h));
}

void client::set_reconnecting_listener(std::function<void()> h)
{
  impl_->set_reconnecting_handler(std::move(h));
}

void client::set_reconnect_listener(std::function<void(unsigned, unsigned)> h)
{
  impl_->set_reconnect_handler(std::move(h));
}

void client::set_error_listener(std::function<void(const std::string&)> h)
{
  impl_->set_error_handler(std::move(h));
}

}  // namespace sioxx
