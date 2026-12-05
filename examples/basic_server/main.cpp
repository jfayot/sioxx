#include <iostream>
#include <sioxx/server.hpp>
#include <string>
#include <utility>

int main(int argc, char** argv)
{
  sioxx::server_options options;
  if (argc == 2 && std::string(argv[1]) == "msgpack")
    options.parser = sioxx::parser_kind::msgpack;
  else if (argc != 1)
  {
    std::cerr << "Usage: sioxx_basic_server [msgpack]\n";
    return 1;
  }

  sioxx::server server(options);
  server.on_connection(
    "/",
    [](const std::shared_ptr<sioxx::server_socket>& peer)
    {
      peer->on("echo",
               [](sioxx::message args, sioxx::server_socket::ack_reply reply)
               {
                 if (reply) reply(std::move(args));
               });
    });

  const auto port = server.listen("127.0.0.1", 3000);
  std::cout << "Listening on http://127.0.0.1:" << port
            << "; press Enter to stop.\n";
  std::cin.get();
  server.sync_close();
}
