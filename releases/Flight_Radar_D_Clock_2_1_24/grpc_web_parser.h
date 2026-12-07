#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fr24 {

struct Flight {
    std::uint32_t flight_id = 0;
    float latitude = 0.0F;
    float longitude = 0.0F;
    std::int32_t track = 0;
    std::int32_t altitude = 0;
    std::int32_t speed = 0;
    std::int32_t timestamp = 0;
    bool on_ground = false;

    bool has_flight_id = false;
    bool has_latitude = false;
    bool has_longitude = false;
    bool has_track = false;
    bool has_altitude = false;
    bool has_speed = false;
    bool has_timestamp = false;
    bool has_on_ground = false;
    std::uint32_t icao_address = 0;
    bool has_icao_address = false;

    std::string callsign;
    std::string flight_number;
    std::string registration;
    std::string aircraft_type;
    std::string origin;
    std::string destination;

    bool has_callsign = false;
    bool has_flight_number = false;
    bool has_registration = false;
    bool has_aircraft_type = false;
    bool has_origin = false;
    bool has_destination = false;
};

struct LiveFeedResponse {
    std::vector<Flight> flights;
    std::uint64_t server_time_ms = 0;
    bool has_server_time_ms = false;
    bool has_data_frame = false;
    bool has_trailer_frame = false;
    std::string grpc_status;
};

bool parse_grpc_web(const std::uint8_t* data,
                    std::size_t size,
                    LiveFeedResponse& output,
                    std::string& error);

}  // namespace fr24
