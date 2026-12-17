// Play Online's address field (findings/31 s.14). Validate before starting
// UDP so that the resolver cannot turn a partial IPv4 address into a different
// host. The name screen supplies at most 32 UTF-16 characters.
#pragma once

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>

namespace net::online_menu {

struct JoinAddress {
  std::string host;
  uint16_t port = 0;
};

enum class AddressError { kNone, kHost, kPort };

inline AddressError ParseJoinAddress(std::string_view text, int default_port, JoinAddress& out) {
  // Require the whole field to be decimal. atoi accepts "123abc" as 123.
  auto decimal = [](std::string_view field, int& value) {
    if (field.empty()) return false;
    const auto end = field.data() + field.size();
    const auto result = std::from_chars(field.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end && field.front() != '-';
  };
  int port = default_port;
  if (const auto colon = text.find(':'); colon != text.npos) {
    if (!decimal(text.substr(colon + 1), port)) return AddressError::kPort;
    text = text.substr(0, colon);
  }
  if (port < 1 || port > 65535) return AddressError::kPort;

  // UDP uses AF_INET. Keep DNS names (including localhost), but require
  // dotted decimal for numeric input. A leading zero can mean octal.
  const bool numeric = text.find_first_not_of("0123456789.") == text.npos;
  auto rest = text;
  int parts = 0;
  for (;;) {
    const auto dot = rest.find('.');
    const auto label = rest.substr(0, dot);
    if (label.empty() || label.front() == '-' || label.back() == '-') return AddressError::kHost;
    if (numeric) {
      int octet = 0;
      if ((label.size() > 1 && label.front() == '0') || !decimal(label, octet) || octet > 255)
        return AddressError::kHost;
      ++parts;
    } else {
      for (char c : label) {
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && c != '-')
          return AddressError::kHost;
      }
    }
    if (dot == rest.npos) break;
    rest.remove_prefix(dot + 1);
  }
  if (numeric && (parts != 4 || text == "0.0.0.0" || text == "255.255.255.255")) return AddressError::kHost;
  out = {std::string(text), uint16_t(port)};
  return AddressError::kNone;
}

}  // namespace net::online_menu
