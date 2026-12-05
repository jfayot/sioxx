/**
 * @file server.hpp
 * @brief Native Engine.IO v4 and Socket.IO server.
 */
#ifndef SIOXX_SERVER_HPP
#define SIOXX_SERVER_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "parser.hpp"

namespace boost::asio
{
class io_context;
}

namespace sioxx
{

namespace detail
{
class server_impl;
struct server_socket_impl;
class server_session;
}  // namespace detail

/** @brief Settings shared by all clients on a listener. */
struct server_options
{
  parser_kind parser{
    parser_kind::json};  ///< Wire format used by every session.
};

/** @brief A server-side connection to one Socket.IO namespace. */
class server_socket
{
 public:
  /** @brief A reply that can be sent once while this namespace is connected. */
  using ack_reply = std::function<void(message)>;

  /** @brief Receives an argument array and an optional acknowledgement reply.
   */
  using event_listener = std::function<void(message, ack_reply)>;

  /** @brief Outcome of a timed server emission. */
  enum class ack_status
  {
    acknowledged,  ///< The client replied.
    timeout,       ///< The deadline expired.
    disconnected   ///< The namespace closed before a reply arrived.
  };

  /** @brief Receives the outcome and a reply array (null on failure). */
  using ack_callback = std::function<void(ack_status, message)>;

  /** @brief Receives a reason when this namespace disconnects. */
  using disconnect_listener = std::function<void(const std::string&)>;

  /** @brief Return the name of this namespace. */
  const std::string& nsp() const;

  /** @brief Return this namespace connection's ID. */
  const std::string& id() const;

  /** @brief Install or clear an event listener from a server callback. */
  void on(const std::string& event, event_listener listener);

  /** @brief Install or clear a disconnect listener from a server callback. */
  void on_disconnect(disconnect_listener listener);

  /** @brief Queue an event from any thread.
   *
   * An array supplies individual arguments, null supplies none, and any
   * other value supplies one. Returns false if the peer or server is closed.
   * Throws std::invalid_argument for an empty or reserved event name.
   */
  bool emit(const std::string& event, const message& data = make_args());

  /** @brief Queue an event with a finite acknowledgement deadline.
   *
   * A true return registers one callback on the server strand. The deadline
   * starts at the call. A false return leaves the callback unregistered.
   * Throws std::invalid_argument for a non-positive timeout, an empty
   * callback, or an empty or reserved event name.
   */
  bool emit(const std::string& event, const message& data,
            std::chrono::milliseconds timeout, ack_callback callback);

  /** @brief Request disconnection of this namespace from any thread. */
  void disconnect();

  server_socket(const server_socket&) = delete;
  server_socket& operator=(const server_socket&) = delete;

 private:
  friend class detail::server_session;
  explicit server_socket(std::shared_ptr<detail::server_socket_impl> impl);

  std::shared_ptr<detail::server_socket_impl> impl_;
};

/** @brief A single-process Socket.IO listener at `/socket.io/`.
 *
 * Callbacks are serialized on the server's Asio strand. Register namespaces
 * and start listening before sharing the server with other threads.
 */
class server
{
 public:
  /** @brief Receives a newly connected namespace handle. */
  using connection_listener =
    std::function<void(std::shared_ptr<server_socket>)>;

  /** @brief Construct a server with library-owned I/O. */
  explicit server(server_options options = {});

  /** @brief Construct a server with a caller-owned context.
   *
   * Keep the context alive until shutdown work has drained. The library never
   * runs or stops this context.
   */
  explicit server(boost::asio::io_context& context,
                  server_options options = {});

  server(const server&) = delete;
  server& operator=(const server&) = delete;

  /** @brief Request shutdown and join the managed worker. Destroy outside
   * callbacks. */
  ~server();

  /** @brief Register a static namespace and its handler before listening.
   *
   * The root namespace is implicit. Names start with '/' and contain no comma
   * or control characters. Registering the same name replaces its handler.
   */
  void on_connection(const std::string& nsp, connection_listener listener);

  /** @brief Bind a numeric IP address and return the actual listening port.
   *
   * Use port zero for an ephemeral port. Bind failures throw synchronously.
   * A successful call starts the listener and can be made once per server.
   */
  std::uint16_t listen(const std::string& address = "127.0.0.1",
                       std::uint16_t port = 0);

  /** @brief Request shutdown from any thread, including server callbacks. */
  void close();

  /** @brief Request shutdown and join the managed worker from outside
   * callbacks.
   *
   * With caller-owned I/O, this requests shutdown. Continue driving the
   * context to complete it.
   */
  void sync_close();

 private:
  std::shared_ptr<detail::server_impl> impl_;
};

}  // namespace sioxx

#endif  // SIOXX_SERVER_HPP
