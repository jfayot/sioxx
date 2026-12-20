/**
 * @file client_options.hpp
 * @brief Configuration options that control the behaviour of a sioxx client.
 */

#ifndef SIOXX_CLIENT_OPTIONS_HPP
#define SIOXX_CLIENT_OPTIONS_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "parser.hpp"

namespace sioxx
{

/**
 * @enum parser_kind
 * @brief Select the wire‑protocol parser used for Socket.IO packets.
 *
 * - **json** – classic text‑based protocol compatible with the reference
 *   `socket.io-parser`.
 * - **msgpack** – binary MessagePack protocol. Select it when the server uses
 *   a compatible MessagePack parser.
 */
enum class parser_kind
{
  json,    ///< Text protocol (default)
  msgpack  ///< Binary MessagePack protocol
};

/**
 * @struct proxy_options
 * @brief Configuration for an HTTP proxy used by a sioxx client.
 *
 * The username and password are optional. When either is non-empty, sioxx
 * sends HTTP Basic credentials to the proxy. Proxy credentials are not
 * included in requests sent through an established tunnel.
 */
struct proxy_options
{
  /** @brief HTTP proxy URI, for example `http://proxy.example.com:8080`. */
  std::string uri;

  /** @brief Optional username for HTTP proxy Basic authentication. */
  std::string username;

  /** @brief Optional password for HTTP proxy Basic authentication. */
  std::string password;
};

/**
 * @brief Per-client limits on incoming data.
 *
 * All limits must be positive. Byte limits are measured before Socket.IO
 * decoding. Custom parsers are responsible for their own decoding limits.
 */
struct resource_limits
{
  /** @brief Bytes in one WS or WSS message, including all fragments. */
  std::size_t max_websocket_message_bytes{16 * 1024 * 1024};

  /** @brief Bytes in one HTTP or HTTPS polling response body. */
  std::size_t max_polling_response_body_bytes{8 * 1024 * 1024};

  /** @brief Beast's header budget for polling and proxy CONNECT responses. */
  std::uint32_t max_http_response_header_bytes{8 * 1024};

  /** @brief Read buffer capacity for polling and its proxy CONNECT responses.
   */
  std::size_t max_polling_read_buffer_bytes{64 * 1024};

  /** @brief Combined bytes in a JSON binary packet header and attachments. */
  std::size_t max_binary_packet_bytes{8 * 1024 * 1024};

  /** @brief Binary attachments in a JSON event or acknowledgement. */
  int max_binary_attachments{64};

  /** @brief Nested containers in JSON, MessagePack, and Engine.IO handshakes.
   *
   * Valid values are 1 through 512. The outermost container counts as one.
   */
  std::size_t max_decode_depth{128};
};

/**
 * @struct client_options
 * @brief All tunable settings for a `sioxx::client`.
 *
 * The struct uses public data members with sensible defaults.
 *
 * @note When `parser_factory` is provided it takes precedence over the
 *       `parser` enum, allowing custom parser implementations.
 */
struct client_options
{
  /** @brief Which built‑in parser to use (default: `json`). */
  parser_kind parser{parser_kind::json};

  /** @brief Optional factory that creates a custom `parser_base` instance.
   *
   * Called once during client construction. A null return causes construction
   * to throw `std::invalid_argument`.
   */
  std::function<std::unique_ptr<parser_base>()> parser_factory;

  /** @brief Verify the TLS certificate chain and server identity.
   *
   * Enabled by default for secure WebSocket and HTTPS polling. The certificate
   * must match the DNS name or IP address in the connection URL, including
   * through a proxy tunnel. Setting this to false disables both checks.
   */
  bool verify_tls{true};

  /** @brief Force Engine.IO HTTP long‑polling instead of WebSocket.
   *
   * Useful for environments where WebSocket upgrades are blocked.
   */
  bool force_http_polling{false};

  /** @brief Extra headers for WebSocket upgrades and HTTP polling requests. */
  std::vector<std::pair<std::string, std::string>> extra_headers;

  /** @brief Optional HTTP proxy and its Basic authentication credentials. */
  std::optional<proxy_options> proxy;

  /** @brief Engine.IO endpoint path (default: `/socket.io/`).
   *
   * This replaces any path supplied to `client::connect()`. A missing leading
   * or trailing slash is added automatically; an empty path uses the default.
   */
  std::string engineio_path{"/socket.io/"};

  /** @brief Additional URL-encoded query parameters for the handshake.
   *
   * Keys and values are percent-encoded. The reserved Engine.IO keys `EIO`,
   * `transport`, and `sid` are rejected by `client::connect()` with
   * `std::invalid_argument`.
   */
  std::map<std::string, std::string> query;

  /** @brief Number of retry attempts; zero disables reconnection. */
  int reconnect_attempts{0};

  /** @brief Initial back-off delay, doubled after each failed attempt. */
  std::chrono::milliseconds reconnect_delay{2000};

  /** @brief Maximum back-off delay between reconnection attempts. */
  std::chrono::milliseconds reconnect_delay_max{30000};

  /** @brief Jitter factor applied to delays, in the range 0 to 1. */
  double reconnect_randomization_factor{0.5};

  /** @brief Incoming transport and built-in decoder limits. */
  resource_limits limits{};
};

}  // namespace sioxx

#endif  // SIOXX_CLIENT_OPTIONS_HPP
