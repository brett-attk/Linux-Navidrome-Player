// LAN discovery helpers. Nothing here touches the real network: probes go to
// an in-process server on 127.0.0.1.

#include "minitest.hpp"

#include "discovery/lan_discovery_detail.hpp"
#include "fake_http_server.hpp"

#include <gio/gio.h>

#include <string>
#include <vector>

using radio::discovery::ServerInfo;
using radio::test::FakeHttpServer;
using radio::test::HttpRequest;
using radio::test::HttpResponse;
namespace detail = radio::discovery::detail;

namespace {

int port_of(const std::string& base_url) {
  return std::stoi(base_url.substr(base_url.rfind(':') + 1));
}

}  // namespace

TEST(LanDiscovery, normalize_and_subsonic_detection) {
  CHECK_EQ(detail::normalize_url("http://nas:4533///"), std::string("http://nas:4533"));
  CHECK_EQ(detail::normalize_url(""), std::string(""));
  CHECK_TRUE(detail::looks_like_subsonic(R"({"subsonic-response":{}})"));
  CHECK_FALSE(detail::looks_like_subsonic("<html>router login</html>"));
}

TEST(LanDiscovery, subnet_hosts_for_slash24_and_smaller) {
  // 192.168.1.37/24 -> .1 .. .254
  const auto hosts = detail::subnet_hosts(0xC0A80125u, 0xFFFFFF00u);
  CHECK_EQ(hosts.size(), static_cast<std::size_t>(254));
  CHECK_EQ(hosts.front(), std::string("192.168.1.1"));
  CHECK_EQ(hosts.back(), std::string("192.168.1.254"));
  // /30 -> two usable hosts
  const auto tiny = detail::subnet_hosts(0x0A000005u, 0xFFFFFFFCu);
  CHECK_EQ(tiny.size(), static_cast<std::size_t>(2));
  CHECK_EQ(tiny.at(0), std::string("10.0.0.5"));
  // Too large to scan, and loopback, are skipped.
  CHECK_TRUE(detail::subnet_hosts(0x0A000005u, 0xFFFF0000u).empty());
  CHECK_TRUE(detail::subnet_hosts(0x7F000001u, 0xFFFFFF00u).empty());
}

TEST(LanDiscovery, parse_jellyfin_reply) {
  const auto ok = detail::parse_jellyfin_reply(
      R"({"Address":"http://192.168.1.5:4533/","Name":"Den","Id":"x"})");
  CHECK_TRUE(ok.has_value());
  if (ok) {
    CHECK_EQ(ok->url, std::string("http://192.168.1.5:4533"));
    CHECK_EQ(ok->name, std::string("Den"));
    CHECK_EQ(ok->source, std::string("udp"));
  }
  const auto unnamed = detail::parse_jellyfin_reply(R"({"Address":"http://h:1"})");
  CHECK_TRUE(unnamed && unnamed->name == "Navidrome");
  CHECK_FALSE(detail::parse_jellyfin_reply(R"({"Name":"no address"})").has_value());
  CHECK_FALSE(detail::parse_jellyfin_reply(R"({"Address":42})").has_value());
  CHECK_FALSE(detail::parse_jellyfin_reply(R"(["Address"])").has_value());
  CHECK_FALSE(detail::parse_jellyfin_reply("garbage{").has_value());
  CHECK_FALSE(detail::parse_jellyfin_reply("").has_value());
}

TEST(LanDiscovery, merge_prefers_udp_and_sorts_by_name) {
  std::vector<ServerInfo> udp = {{"Zed", "http://10.0.0.9:4533/", "udp"},
                                 {"Alpha", "http://10.0.0.2:4533", "udp"}};
  std::vector<ServerInfo> probed = {{"Navidrome @ 10.0.0.9", "http://10.0.0.9:4533", "probe"},
                                    {"Navidrome @ 10.0.0.4", "http://10.0.0.4:4533", "probe"}};
  const auto merged = detail::merge_results(udp, probed);
  CHECK_EQ(merged.size(), static_cast<std::size_t>(3));
  CHECK_EQ(merged.at(0).name, std::string("Alpha"));
  CHECK_EQ(merged.at(1).name, std::string("Navidrome @ 10.0.0.4"));
  CHECK_EQ(merged.at(2).name, std::string("Zed"));
  CHECK_EQ(merged.at(2).source, std::string("udp"));
  CHECK_TRUE(detail::merge_results({}, {}).empty());
}

TEST(LanDiscovery, probe_http_accepts_only_subsonic_servers) {
  FakeHttpServer navidrome([](const HttpRequest& req) {
    if (req.path == "/rest/ping") {
      return HttpResponse{200, "application/json",
                          R"({"subsonic-response":{"status":"failed","error":{"code":10}}})"};
    }
    return HttpResponse{404, "text/plain", "no"};
  });
  FakeHttpServer router([](const HttpRequest&) {
    return HttpResponse{200, "text/html", "<html>Router</html>"};
  });
  // Unauthenticated ping still returns a Subsonic envelope: that is a server.
  CHECK_TRUE(detail::probe_http(navidrome.base_url()));
  CHECK_FALSE(detail::probe_http(router.base_url()));
  CHECK_FALSE(detail::probe_http("not a url"));
  CHECK_EQ(navidrome.count("/rest/ping"), static_cast<std::size_t>(1));
}

TEST(LanDiscovery, tcp_open_detects_listening_port) {
  std::string closed_url;
  {
    FakeHttpServer gone([](const HttpRequest&) { return HttpResponse{}; });
    closed_url = gone.base_url();
  }
  FakeHttpServer server([](const HttpRequest&) { return HttpResponse{}; });
  CHECK_TRUE(detail::tcp_open("127.0.0.1", port_of(server.base_url()), 500));
  CHECK_FALSE(detail::tcp_open("127.0.0.1", port_of(closed_url), 500));
  CHECK_FALSE(detail::tcp_open("not-an-ip", 80, 100));
}
