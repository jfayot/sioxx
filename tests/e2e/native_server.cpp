#include <chrono>
#include <iostream>
#include <sioxx/server.hpp>
#include <string>
#include <utility>

int main(int argc, char** argv)
{
  using namespace std::chrono_literals;

  sioxx::server_options options;
  if (argc > 1 && std::string(argv[1]) == "msgpack")
    options.parser = sioxx::parser_kind::msgpack;
  sioxx::server server(options);
  auto install = [](const std::shared_ptr<sioxx::server_socket>& peer)
  {
    peer->on("echo",
             [](sioxx::message args, sioxx::server_socket::ack_reply reply)
             {
               if (reply) reply(std::move(args));
             });
    peer->on(
      "probe",
      [peer](sioxx::message args, sioxx::server_socket::ack_reply reply)
      {
        peer->emit(
          "question", args, 3s,
          [reply = std::move(reply)](sioxx::server_socket::ack_status status,
                                     sioxx::message response)
          {
            if (reply &&
                status == sioxx::server_socket::ack_status::acknowledged)
              reply(std::move(response));
          });
      });
  };
  server.on_connection("/", install);
  server.on_connection("/chat", install);

  std::cout << server.listen() << std::endl;
  std::string input;
  std::getline(std::cin, input);
  server.sync_close();
}
