#pragma once

// Pieces of LAN discovery, exposed for unit tests. Only LanDiscovery::start()
// is meant for app code.

#include "discovery/lan_discovery.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace radio::discovery::detail {

std::string normalize_url(std::string url);

// True if an HTTP body is a Subsonic API envelope.
bool looks_like_subsonic(const std::string& body);

// GET <url>/rest/ping and check the reply is a Subsonic envelope (blocking).
bool probe_http(const std::string& url);

// Non-blocking connect with a timeout.
bool tcp_open(const std::string& ip, int port, int timeout_ms);

// Every host address of a /24-or-smaller IPv4 network, in host byte order
// input. Loopback and networks larger than /24 give an empty list.
std::vector<std::string> subnet_hosts(std::uint32_t ip, std::uint32_t mask);

// A Jellyfin-style discovery reply ({"Address":..,"Name":..}), or nullopt
// when it is malformed or has no address.
std::optional<ServerInfo> parse_jellyfin_reply(std::string_view reply);

// Deduplicate by URL (UDP replies win over port probes), sorted by name.
std::vector<ServerInfo> merge_results(std::vector<ServerInfo> udp,
                                      std::vector<ServerInfo> probed);

std::vector<std::string> local_subnet_hosts();
std::vector<ServerInfo> jellyfin_udp_discover(unsigned timeout_ms);
std::vector<ServerInfo> port_probe_discover(LanDiscovery::ProgressCb progress,
                                            unsigned timeout_ms);

}  // namespace radio::discovery::detail
