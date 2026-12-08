#pragma once

#include "grpc_web_parser.h"

#include <cstdint>
#include <string>
#include <vector>

namespace fr24 {

struct WebFeedResult {
    std::vector<Flight> flights;
    std::uint64_t server_time_ms = 0;
    bool has_server_time_ms = false;
    int http_code = 0;
    std::size_t response_bytes = 0;
    unsigned long elapsed_ms = 0;
    unsigned long parse_ms = 0;
};

bool fetch_web_live_feed(float north, float south, float west, float east,
                         std::uint32_t limit, std::uint32_t max_age_seconds,
                         WebFeedResult& result, std::string& error);

}  // namespace fr24