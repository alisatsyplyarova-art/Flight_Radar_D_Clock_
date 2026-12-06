#pragma once

#include <cstddef>
#include <cstdint>

namespace fr24 {

struct LiveFeedRequestOptions {
    float north = 40.9F;
    float south = 40.6F;
    float west = -74.2F;
    float east = -73.7F;
    std::uint32_t limit = 50;
    std::uint32_t max_age_seconds = 14400;
};

// Writes one complete uncompressed gRPC-Web LiveFeed request frame.
// Returns false on invalid options or insufficient output capacity.
// No dynamic allocation is performed by this encoder.
bool encode_live_feed_request(const LiveFeedRequestOptions& options,
                              std::uint8_t* output,
                              std::size_t capacity,
                              std::size_t& output_size,
                              const char** error);

}  // namespace fr24
