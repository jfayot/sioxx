/**
 * @file sioxx.hpp
 * @brief Master header that pulls in the complete public API of the sioxx
 * library.
 *
 * Including this file brings in the client, server, and supporting types.
 *
 * @note The header uses IWYU‑style `#include` directives with `export` pragma
 *       so that downstream translation units see the full definitions.
 */
#ifndef SIOXX_SIOXX_HPP
#define SIOXX_SIOXX_HPP

#include "sioxx/client.hpp"          // IWYU pragma: export
#include "sioxx/client_options.hpp"  // IWYU pragma: export
#include "sioxx/message.hpp"         // IWYU pragma: export
#include "sioxx/packet.hpp"          // IWYU pragma: export
#include "sioxx/parser.hpp"          // IWYU pragma: export
#include "sioxx/server.hpp"          // IWYU pragma: export
#include "sioxx/socket.hpp"          // IWYU pragma: export

#endif  // SIOXX_SIOXX_HPP
