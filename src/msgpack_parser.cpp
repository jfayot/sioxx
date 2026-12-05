#include "msgpack_parser.hpp"

#include <limits>

#include "bounded_json.hpp"

namespace sioxx
{

void msgpack_parser::encode(const packet& packet,
                            const frame_writer& write) const
{
  json obj = json::object();
  obj["type"] = static_cast<int>(packet.type);
  obj["nsp"] = packet.nsp;
  if (packet.id >= 0) obj["id"] = packet.id;
  if (!packet.data.is_null()) obj["data"] = packet.data;

  std::vector<uint8_t> bytes = json::to_msgpack(obj);
  write(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
        true);
}

bool msgpack_parser::decode(const std::string& payload, bool is_binary,
                            packet& out)
{
  if (!is_binary) return false;
  try
  {
    const auto obj =
      detail::parse_bounded_json(payload, json::input_format_t::msgpack);
    if (obj.is_discarded()) return false;
    out.type = static_cast<packet_type>(obj.value("type", 0));
    out.nsp = obj.value("nsp", std::string("/"));
    out.id =
      obj.contains("id") && !obj["id"].is_null() ? obj["id"].get<int>() : -1;
    out.data = obj.contains("data") ? obj["data"] : json();
    out.attachments = 0;
    return true;
  }
  catch (const std::exception&)
  {
    return false;
  }
}

namespace
{
bool nonnegative_integer(const json& value, int max)
{
  if (value.is_number_unsigned())
    return value.get<std::uint64_t>() <= static_cast<std::uint64_t>(max);
  if (!value.is_number_integer()) return false;
  const auto number = value.get<std::int64_t>();
  return number >= 0 && number <= max;
}
}  // namespace

bool msgpack_parser::decode_server(const std::string& payload, bool is_binary,
                                   packet& out)
{
  if (!is_binary) return false;
  const auto obj =
    detail::parse_bounded_json(payload, json::input_format_t::msgpack);
  if (!obj.is_object()) return false;
  const auto type = obj.find("type");
  const auto nsp = obj.find("nsp");
  const auto id = obj.find("id");
  if (type == obj.end() ||
      !nonnegative_integer(*type,
                           static_cast<int>(packet_type::connect_error)) ||
      nsp == obj.end() || !nsp->is_string() ||
      (id != obj.end() &&
       !nonnegative_integer(*id, (std::numeric_limits<int>::max)())))
    return false;

  out.type = static_cast<packet_type>(type->get<int>());
  out.nsp = nsp->get<std::string>();
  out.id = id != obj.end() ? id->get<int>() : -1;
  out.data = obj.value("data", json());
  // socket.io-msgpack-parser encodes omitted JavaScript auth as fixext 1
  // with type and payload zero (notepack.io's undefined).
  if (out.type == packet_type::connect && out.data.is_binary())
  {
    const auto& binary = out.data.get_binary();
    if (binary.has_subtype() && binary.subtype() == 0 && binary.size() == 1 &&
        binary.front() == 0)
      out.data = nullptr;
  }
  out.attachments = 0;
  return true;
}

}  // namespace sioxx
