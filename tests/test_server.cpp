#include <gtest/gtest.h>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <chrono>
#include <future>
#include <limits>
#include <sioxx/sioxx.hpp>
#include <thread>
#include <tuple>

namespace
{

using namespace std::chrono_literals;
namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using tcp = net::ip::tcp;
using peer_ptr = std::shared_ptr<sioxx::server_socket>;
using ack_status = sioxx::server_socket::ack_status;
using ack_result = std::pair<ack_status, sioxx::message>;

std::string url(std::uint16_t port)
{
  return "http://127.0.0.1:" + std::to_string(port);
}

void on_echo(const peer_ptr& peer)
{
  peer->on("echo",
           [](sioxx::message args, sioxx::server_socket::ack_reply reply)
           {
             if (!reply) return;
             reply(args);
             reply(sioxx::make_args("duplicate"));
           });
}

class NativeServer
    : public testing::TestWithParam<std::tuple<sioxx::parser_kind, bool>>
{
};

TEST_P(NativeServer, NamespacesBinaryEventsAndAcknowledgements)
{
  std::promise<peer_ptr> first_peer, second_peer;
  std::promise<void> connected_root, rejected, disconnected_chat;
  std::promise<sioxx::message> root_echo, chat_echo;
  std::promise<ack_result> server_ack, timed_out, cancelled;
  auto first = first_peer.get_future();
  auto second = second_peer.get_future();
  auto root_ready = connected_root.get_future();
  auto rejection = rejected.get_future();
  auto disconnected = disconnected_chat.get_future();
  auto root_reply = root_echo.get_future();
  auto chat_reply = chat_echo.get_future();
  auto server_reply = server_ack.get_future();
  auto timed = timed_out.get_future();
  auto closed = cancelled.get_future();

  const auto [parser, polling] = GetParam();
  sioxx::server server({parser});
  int joins = 0;
  server.on_connection("/", on_echo);
  server.on_connection(
    "/chat",
    [&](peer_ptr peer)
    {
      on_echo(peer);
      (joins++ == 0 ? first_peer : second_peer).set_value(std::move(peer));
    });

  sioxx::client_options options;
  options.parser = parser;
  options.force_http_polling = polling;
  options.reconnect_attempts = 0;
  sioxx::client client(options);
  auto root = client.socket("/");
  auto chat = client.socket("/chat");
  auto missing = client.socket("/missing");
  root->on_connect([&] { connected_root.set_value(); });
  missing->on("connect_error", [&](const std::string&, sioxx::message)
              { rejected.set_value(); });
  chat->on_disconnect([&](const std::string&)
                      { disconnected_chat.set_value(); });
  chat->on("probe",
           [](const std::string&, sioxx::message args,
              sioxx::socket::ack_callback reply)
           {
             if (reply) reply(std::move(args));
           });

  client.connect(url(server.listen()));
  ASSERT_EQ(root_ready.wait_for(5s), std::future_status::ready);
  ASSERT_EQ(first.wait_for(5s), std::future_status::ready);
  ASSERT_EQ(rejection.wait_for(5s), std::future_status::ready);
  const auto peer = first.get();
  EXPECT_EQ(peer->nsp(), "/chat");
  EXPECT_NE(peer->id(), client.get_sessionid());

  const auto payload = sioxx::make_args(
    sioxx::json{
      {"nested", sioxx::make_args(sioxx::binary_message({0, 1, 255}))}},
    "last argument");
  chat->emit("echo", payload, [&](sioxx::message args)
             { chat_echo.set_value(std::move(args)); });
  ASSERT_EQ(chat_reply.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(chat_reply.get(), payload);

  ASSERT_TRUE(peer->emit("probe", payload, 3s,
                         [&](ack_status status, sioxx::message data)
                         { server_ack.set_value({status, std::move(data)}); }));
  ASSERT_EQ(server_reply.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(server_reply.get(),
            (ack_result{ack_status::acknowledged, payload}));

  ASSERT_TRUE(peer->emit("unhandled", {}, 30ms,
                         [&](ack_status status, sioxx::message data)
                         { timed_out.set_value({status, std::move(data)}); }));
  ASSERT_EQ(timed.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(timed.get(), (ack_result{ack_status::timeout, nullptr}));

  ASSERT_TRUE(peer->emit("unhandled", {}, 5s,
                         [&](ack_status status, sioxx::message data)
                         { cancelled.set_value({status, std::move(data)}); }));
  peer->disconnect();
  ASSERT_EQ(closed.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(closed.get(), (ack_result{ack_status::disconnected, nullptr}));
  ASSERT_EQ(disconnected.wait_for(5s), std::future_status::ready);
  chat->on_disconnect({});
  EXPECT_FALSE(peer->emit("stale"));

  root->emit("echo", payload, [&](sioxx::message args)
             { root_echo.set_value(std::move(args)); });
  ASSERT_EQ(root_reply.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(root_reply.get(), payload);
  chat->connect();
  ASSERT_EQ(second.wait_for(5s), std::future_status::ready);
  EXPECT_NE(second.get()->id(), peer->id());
  server.sync_close();
  client.sync_close();
}

INSTANTIATE_TEST_SUITE_P(
  ParsersAndTransports, NativeServer,
  testing::Combine(testing::Values(sioxx::parser_kind::json,
                                   sioxx::parser_kind::msgpack),
                   testing::Bool()));

TEST(Server, CallerOwnedContextAndShutdownFromCallback)
{
  std::promise<std::thread::id> called_on;
  auto called = called_on.get_future();
  net::io_context context;
  sioxx::server server(context);
  server.on_connection("/",
                       [&](peer_ptr)
                       {
                         server.close();
                         called_on.set_value(std::this_thread::get_id());
                       });
  auto port = server.listen();
  std::thread runner([&] { context.run(); });
  struct drain
  {
    sioxx::server& server;
    std::thread& runner;
    ~drain()
    {
      server.close();
      runner.join();
    }
  } guard{server, runner};

  sioxx::client_options options;
  options.reconnect_attempts = 0;
  sioxx::client client(options);
  client.socket("/");
  client.connect(url(port));
  ASSERT_EQ(called.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(called.get(), runner.get_id());
}

TEST(Server, ManagedShutdownSettlesPendingAckAndLeavesStaleHandleSafe)
{
  std::promise<peer_ptr> connected;
  std::promise<ack_status> outcome;
  auto peer = connected.get_future();
  auto result = outcome.get_future();
  sioxx::client_options options;
  options.reconnect_attempts = 0;
  sioxx::client client(options);
  const auto root = client.socket("/");
  peer_ptr retained;
  {
    sioxx::server server;
    server.on_connection(
      "/", [&](peer_ptr handle) { connected.set_value(std::move(handle)); });
    client.connect(url(server.listen()));
    ASSERT_EQ(peer.wait_for(5s), std::future_status::ready);
    retained = peer.get();
    ASSERT_TRUE(retained->emit("no-reply", {}, 30s,
                               [&](ack_status status, sioxx::message)
                               { outcome.set_value(status); }));
    server.sync_close();
    ASSERT_EQ(result.wait_for(0s), std::future_status::ready);
    EXPECT_EQ(result.get(), ack_status::disconnected);
  }
  EXPECT_FALSE(retained->emit("stale"));
}

constexpr auto polling_path = "/socket.io/?EIO=4&transport=polling";

tcp::socket request(net::io_context& context, std::uint16_t port,
                    const std::string& target,
                    const std::string& method = "GET",
                    const std::string& headers = "")
{
  tcp::socket socket(context);
  socket.connect({net::ip::address_v4::loopback(), port});
  const auto request = method + " " + target +
                       " HTTP/1.1\r\nHost: localhost:" + std::to_string(port) +
                       "\r\n" + headers + "\r\n";
  net::write(socket, net::buffer(request));
  return socket;
}

http::response<http::string_body> response(tcp::socket& socket)
{
  http::response<http::string_body> result;
  beast::flat_buffer buffer;
  http::read(socket, buffer, result);
  return result;
}

TEST(Server, PollingOverlapAndHttpLimits)
{
  sioxx::server server;
  const auto port = server.listen();
  net::io_context context;
  auto open = request(context, port, polling_path);
  const auto handshake = response(open);
  ASSERT_EQ(handshake.result(), http::status::ok);
  ASSERT_FALSE(handshake.body().empty());
  ASSERT_EQ(handshake.body().front(), '0');
  const auto data = sioxx::json::parse(handshake.body().substr(1));
  EXPECT_EQ(data.at("upgrades"), sioxx::json::array());
  EXPECT_EQ(data.at("maxPayload"), 1'000'000);
  const auto target =
    std::string(polling_path) + "&sid=" + data.at("sid").get<std::string>();

  auto first = request(context, port, target);
  auto second = request(context, port, target);
  const auto a = response(first);
  const auto b = response(second);
  const auto& error = a.result() == http::status::ok ? b : a;
  const auto& close = a.result() == http::status::ok ? a : b;
  EXPECT_EQ(error.result(), http::status::bad_request);
  EXPECT_EQ(close.result(), http::status::ok);
  EXPECT_EQ(close.body(), "1");

  auto stale = request(context, port, target);
  EXPECT_EQ(response(stale).result(), http::status::bad_request);
  auto large =
    request(context, port, target, "POST", "Content-Length: 1000001\r\n");
  EXPECT_EQ(response(large).result(), http::status::payload_too_large);
  auto cross_origin = request(context, port, polling_path, "GET",
                              "Origin: https://elsewhere.example\r\n");
  EXPECT_EQ(response(cross_origin).result(), http::status::forbidden);
}

TEST(Server, OverlappingPollingPostClosesTheSession)
{
  sioxx::server server;
  const auto port = server.listen();
  net::io_context context;
  auto open = request(context, port, polling_path);
  const auto handshake = response(open);
  ASSERT_EQ(handshake.result(), http::status::ok);
  const auto data = sioxx::json::parse(handshake.body().substr(1));
  const auto target =
    std::string(polling_path) + "&sid=" + data.at("sid").get<std::string>();

  auto first = request(context, port, target, "POST", "Content-Length: 2\r\n");
  auto second = request(context, port, target, "POST", "Content-Length: 2\r\n");
  const auto read_status = [](tcp::socket& socket)
  {
    beast::flat_buffer buffer;
    http::response<http::string_body> result;
    beast::error_code ec;
    http::read(socket, buffer, result, ec);
    if (ec)
    {
      EXPECT_TRUE(ec == http::error::end_of_stream ||
                  ec == net::error::connection_reset);
      return http::status::unknown;
    }
    return result.result();
  };
  const auto a = read_status(first);
  const auto b = read_status(second);
  EXPECT_EQ(a == http::status::bad_request ? b : a, http::status::unknown);
  EXPECT_EQ(a == http::status::unknown ? b : a, http::status::bad_request);
  auto stale = request(context, port, target);
  EXPECT_EQ(response(stale).result(), http::status::bad_request);
}

TEST(Server, StrictMessagePackRejectsMalformedAndWrongParser)
{
  sioxx::server server({sioxx::parser_kind::msgpack});
  const auto port = server.listen();
  net::io_context context;
  constexpr auto target = "/socket.io/?EIO=4&transport=websocket";
  const std::string host = "127.0.0.1:" + std::to_string(port);
  const auto invalid_packets = {
    sioxx::json{{"nsp", "/"}},
    sioxx::json{{"type", 0}},
    sioxx::json{{"type", 0}, {"nsp", "/"}, {"id", 1ull << 32}},
    sioxx::json{{"type", 0}, {"nsp", "/"}, {"id", 0.5}},
  };
  auto expect_rejection = [&](const std::string& payload, bool binary)
  {
    ws::stream<tcp::socket> socket(context);
    socket.next_layer().connect({net::ip::address_v4::loopback(), port});
    socket.handshake(host, target);
    beast::flat_buffer buffer;
    socket.read(buffer);
    EXPECT_EQ(beast::buffers_to_string(buffer.data()).front(), '0');
    buffer.consume(buffer.size());
    socket.binary(binary);
    socket.write(net::buffer(payload));
    beast::error_code ec;
    socket.read(buffer, ec);
    EXPECT_TRUE(ec);
  };
  for (const auto& packet : invalid_packets)
  {
    const auto bytes = sioxx::json::to_msgpack(packet);
    expect_rejection(std::string(bytes.begin(), bytes.end()), true);
  }
  expect_rejection("40", false);
  expect_rejection(std::string(1'000'001, 'x'), true);
}

TEST(Server, LateAckCannotCompleteAnEmissionAfterNamespaceRejoin)
{
  std::promise<ack_result> old_ack, new_ack;
  auto old_result = old_ack.get_future();
  auto new_result = new_ack.get_future();
  int joins = 0;
  sioxx::server server;
  server.on_connection("/chat",
                       [&](peer_ptr peer)
                       {
                         auto& result = joins++ == 0 ? old_ack : new_ack;
                         peer->emit(
                           "probe", {}, 5s,
                           [&result](ack_status status, sioxx::message data)
                           { result.set_value({status, std::move(data)}); });
                       });
  const auto port = server.listen();

  net::io_context context;
  ws::stream<tcp::socket> socket(context);
  socket.next_layer().connect({net::ip::address_v4::loopback(), port});
  socket.handshake("127.0.0.1:" + std::to_string(port),
                   "/socket.io/?EIO=4&transport=websocket");
  const auto read = [&]
  {
    beast::flat_buffer buffer;
    socket.read(buffer);
    return beast::buffers_to_string(buffer.data());
  };
  const auto send = [&](const std::string& payload)
  { socket.write(net::buffer(payload)); };

  EXPECT_EQ(read().front(), '0');
  send("40/chat,");
  EXPECT_EQ(read().find("40/chat,"), 0u);
  EXPECT_EQ(read(), "42/chat,0[\"probe\"]");
  send("41/chat,");
  send("43/chat,0[\"disconnected\"]");
  send("40/chat,");
  EXPECT_EQ(read().find("40/chat,"), 0u);
  EXPECT_EQ(read(), "42/chat,1[\"probe\"]");
  send("43/chat,0[\"stale\"]");
  send("43/chat,1[\"current\"]");

  ASSERT_EQ(old_result.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(old_result.get(), (ack_result{ack_status::disconnected, nullptr}));
  ASSERT_EQ(new_result.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(new_result.get(), (ack_result{ack_status::acknowledged,
                                          sioxx::make_args("current")}));
}

}  // namespace
