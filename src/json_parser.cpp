#include "json_parser.hpp"

#include <cctype>
#include <cstdint>
#include <limits>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "bounded_json.hpp"

namespace sioxx
{
namespace
{
constexpr int max_binary_attachments = 64;
constexpr std::size_t max_binary_packet_size = 8 * 1024 * 1024;

void deconstruct_binary(json& value, std::vector<std::string>& attachments)
{
  if (value.is_binary())
  {
    const auto& binary = value.get_binary();
    std::string attachment;
    attachment.reserve(binary.size());
    for (const auto byte : binary)
      attachment.push_back(static_cast<char>(byte));
    const auto index = attachments.size();
    attachments.push_back(std::move(attachment));
    value = json{{"_placeholder", true}, {"num", index}};
    return;
  }

  if (!value.is_array() && !value.is_object()) return;
  for (auto& child : value) deconstruct_binary(child, attachments);
}

bool parse_nonnegative_int(const std::string& value, size_t begin, size_t end,
                           int& out)
{
  if (begin == end) return false;
  int result = 0;
  for (size_t i = begin; i < end; ++i)
  {
    const auto character = static_cast<unsigned char>(value[i]);
    if (!std::isdigit(character)) return false;
    const int digit = value[i] - '0';
    if (result > (std::numeric_limits<int>::max() - digit) / 10) return false;
    result = result * 10 + digit;
  }
  out = result;
  return true;
}

bool is_binary_placeholder(const json& value)
{
  return value.is_object() && value.contains("_placeholder") &&
         value["_placeholder"].is_boolean() &&
         value["_placeholder"].get<bool>();
}

bool read_placeholder_index(const json& value, std::uint64_t& index)
{
  if (!value.contains("num")) return false;

  const auto& number = value["num"];
  if (number.is_number_unsigned())
  {
    index = number.get<std::uint64_t>();
    return true;
  }
  if (!number.is_number_integer()) return false;

  const auto signed_index = number.get<std::int64_t>();
  if (signed_index < 0) return false;
  index = static_cast<std::uint64_t>(signed_index);
  return true;
}

bool collect_placeholder_indices(const json& value, int attachment_count,
                                 std::set<std::uint64_t>& indices)
{
  if (is_binary_placeholder(value))
  {
    std::uint64_t index = 0;
    if (!read_placeholder_index(value, index)) return false;
    if (index >= static_cast<std::uint64_t>(attachment_count)) return false;
    return indices.insert(index).second;
  }

  if (!value.is_array() && !value.is_object()) return true;
  for (const auto& child : value)
  {
    if (!collect_placeholder_indices(child, attachment_count, indices))
      return false;
  }
  return true;
}

bool has_valid_placeholders(const json& data, int attachment_count)
{
  std::set<std::uint64_t> indices;
  return collect_placeholder_indices(data, attachment_count, indices) &&
         indices.size() == static_cast<size_t>(attachment_count);
}

void reconstruct_binary(json& value,
                        const std::vector<std::string>& attachments)
{
  if (is_binary_placeholder(value))
  {
    const auto index = value["num"].get<size_t>();
    std::vector<std::uint8_t> bytes;
    bytes.reserve(attachments[index].size());
    for (const auto byte : attachments[index])
      bytes.push_back(static_cast<unsigned char>(byte));
    value = json::binary(std::move(bytes));
    return;
  }

  if (!value.is_array() && !value.is_object()) return;
  for (auto& child : value) reconstruct_binary(child, attachments);
}

}  // namespace

void json_parser::encode(const packet& packet, const frame_writer& write) const
{
  sioxx::packet encoded = packet;
  std::vector<std::string> attachments;
  if (encoded.type == packet_type::event ||
      encoded.type == packet_type::binary_event ||
      encoded.type == packet_type::ack ||
      encoded.type == packet_type::binary_ack)
    deconstruct_binary(encoded.data, attachments);

  if (attachments.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
    throw std::length_error("too many Socket.IO binary attachments");

  if (attachments.empty())
  {
    if (encoded.type == packet_type::binary_event)
      encoded.type = packet_type::event;
    else if (encoded.type == packet_type::binary_ack)
      encoded.type = packet_type::ack;
  }
  else
  {
    if (encoded.type == packet_type::event)
      encoded.type = packet_type::binary_event;
    else if (encoded.type == packet_type::ack)
      encoded.type = packet_type::binary_ack;
  }
  encoded.attachments = static_cast<int>(attachments.size());

  std::string out;
  out += std::to_string(static_cast<int>(encoded.type));

  if (encoded.type == packet_type::binary_event ||
      encoded.type == packet_type::binary_ack)
  {
    out += std::to_string(encoded.attachments);
    out += '-';
  }

  if (!encoded.nsp.empty() && encoded.nsp != "/")
  {
    out += encoded.nsp;
    out += ',';
  }

  if (encoded.id >= 0)
  {
    out += std::to_string(encoded.id);
  }

  if (!encoded.data.is_null())
  {
    out += encoded.data.dump();
  }

  write(out, false);
  for (const auto& attachment : attachments) write(attachment, true);
}

bool json_parser::decode(const std::string& payload, bool is_binary,
                         packet& out)
{
  return decode_packet(payload, is_binary, out, false) ==
         decode_result::complete;
}

json_parser::decode_result json_parser::decode_packet(
  const std::string& payload, bool is_binary, packet& out, bool strict)
{
  if (pending_binary_packet_)
  {
    if (is_binary)
    {
      auto& pending = *pending_binary_packet_;
      if (payload.size() > pending.remaining_bytes)
      {
        pending_binary_packet_.reset();
        return decode_result::invalid;
      }
      pending.attachments.push_back(payload);
      pending.remaining_bytes -= payload.size();
      if (pending.attachments.size() <
          static_cast<size_t>(pending.header.attachments))
        return decode_result::incomplete;

      reconstruct_binary(pending.header.data, pending.attachments);
      out = std::move(pending.header);
      pending_binary_packet_.reset();
      return decode_result::complete;
    }

    pending_binary_packet_.reset();
    if (strict) return decode_result::invalid;
  }

  if (is_binary || payload.empty()) return decode_result::invalid;

  size_t i = 0;
  if (!std::isdigit(static_cast<unsigned char>(payload[i])))
    return decode_result::invalid;
  int type = payload[i] - '0';
  if (type < 0 || type > 6) return decode_result::invalid;
  packet decoded;
  decoded.type = static_cast<packet_type>(type);
  ++i;

  decoded.attachments = 0;
  const bool has_attachments = decoded.type == packet_type::binary_event ||
                               decoded.type == packet_type::binary_ack;
  if (has_attachments)
  {
    if (payload.size() > max_binary_packet_size) return decode_result::invalid;
    size_t dash = payload.find('-', i);
    if (dash == std::string::npos) return decode_result::invalid;
    if (!parse_nonnegative_int(payload, i, dash, decoded.attachments) ||
        decoded.attachments == 0 ||
        decoded.attachments > max_binary_attachments)
      return decode_result::invalid;
    i = dash + 1;
  }

  if (i < payload.size() && payload[i] == '/')
  {
    size_t comma = payload.find(',', i);
    if (comma == std::string::npos)
    {
      decoded.nsp = payload.substr(i);
      i = payload.size();
    }
    else
    {
      decoded.nsp = payload.substr(i, comma - i);
      i = comma + 1;
    }
  }
  else
  {
    decoded.nsp = "/";
  }

  size_t id_start = i;
  while (i < payload.size() &&
         std::isdigit(static_cast<unsigned char>(payload[i])))
    ++i;
  if (i > id_start)
  {
    if (!parse_nonnegative_int(payload, id_start, i, decoded.id))
      return decode_result::invalid;
  }
  else
  {
    decoded.id = -1;
  }

  if (i < payload.size())
  {
    decoded.data =
      detail::parse_bounded_json(std::string_view(payload).substr(i));
    if (decoded.data.is_discarded()) return decode_result::invalid;
  }

  if (has_attachments)
  {
    if (!has_valid_placeholders(decoded.data, decoded.attachments))
      return decode_result::invalid;
    pending_binary_packet_ = binary_assembly{
      std::move(decoded), {}, max_binary_packet_size - payload.size()};
    return decode_result::incomplete;
  }

  out = std::move(decoded);
  return decode_result::complete;
}

}  // namespace sioxx
