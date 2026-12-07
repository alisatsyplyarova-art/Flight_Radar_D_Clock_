#include "grpc_web_parser.h"

#include <cstring>
#include <cstddef>
#include <cstdint>
#include <string>

namespace fr24 {
namespace {

class Reader {
public:
    Reader(const std::uint8_t* data, std::size_t size)
        : data_(data), size_(size), pos_(0) {}

    bool done() const { return pos_ == size_; }
    std::size_t remaining() const { return size_ - pos_; }
    const std::string& error() const { return error_; }

    bool varint(std::uint64_t& value) {
        value = 0;
        for (unsigned i = 0; i < 10; ++i) {
            if (pos_ >= size_) return fail("Truncated protobuf varint");
            const std::uint8_t byte = data_[pos_++];
            if (i == 9 && byte > 1) return fail("Protobuf varint exceeds 64 bits");
            value |= static_cast<std::uint64_t>(byte & 0x7FU) << (7U * i);
            if ((byte & 0x80U) == 0) return true;
        }
        return fail("Protobuf varint is too long");
    }

    bool bytes(std::size_t length, const std::uint8_t*& ptr) {
        if (length > remaining()) return fail("Length-delimited field exceeds message");
        ptr = data_ + pos_;
        pos_ += length;
        return true;
    }

    bool string(std::string& value) {
        std::uint64_t length = 0;
        if (!varint(length)) return false;
        if (length > remaining()) return fail("Length-delimited field exceeds message");
        const std::uint8_t* ptr = nullptr;
        if (!bytes(static_cast<std::size_t>(length), ptr)) return false;
        value.assign(reinterpret_cast<const char*>(ptr), static_cast<std::size_t>(length));
        return true;
    }

    bool fixed32(std::uint32_t& value) {
        if (remaining() < 4) return fail("Truncated 32-bit protobuf field");
        value = static_cast<std::uint32_t>(data_[pos_]) |
                (static_cast<std::uint32_t>(data_[pos_ + 1]) << 8U) |
                (static_cast<std::uint32_t>(data_[pos_ + 2]) << 16U) |
                (static_cast<std::uint32_t>(data_[pos_ + 3]) << 24U);
        pos_ += 4;
        return true;
    }

    bool skip(std::uint8_t wire) {
        std::uint64_t length = 0;
        const std::uint8_t* ignored = nullptr;
        switch (wire) {
        case 0:
            return varint(length);
        case 1:
            if (remaining() < 8) return fail("Truncated 64-bit protobuf field");
            pos_ += 8;
            return true;
        case 2:
            if (!varint(length)) return false;
            if (length > remaining()) return fail("Length-delimited field exceeds message");
            return bytes(static_cast<std::size_t>(length), ignored);
        case 5:
            if (remaining() < 4) return fail("Truncated 32-bit protobuf field");
            pos_ += 4;
            return true;
        default:
            return fail("Unsupported protobuf wire type");
        }
    }

private:
    bool fail(const char* message) {
        if (error_.empty()) error_ = message;
        return false;
    }

    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t pos_;
    std::string error_;
};

bool next_field(Reader& reader, std::uint32_t& number, std::uint8_t& wire) {
    std::uint64_t tag = 0;
    if (!reader.varint(tag)) return false;
    const std::uint64_t field = tag >> 3U;
    wire = static_cast<std::uint8_t>(tag & 7U);
    if (field == 0 || field > 0x1FFFFFFFU) return false;
    number = static_cast<std::uint32_t>(field);
    return true;
}

bool parse_route(const std::uint8_t* data, std::size_t size, Flight& flight,
                 std::string& error) {
    Reader reader(data, size);
    while (!reader.done()) {
        std::uint32_t field = 0;
        std::uint8_t wire = 0;
        if (!next_field(reader, field, wire)) {
            error = reader.error().empty() ? "Invalid Route field tag" : reader.error();
            return false;
        }
        if (field == 1 || field == 2) {
            if (wire != 2) { error = "Wrong wire type in Route"; return false; }
            std::string value;
            if (!reader.string(value)) { error = reader.error(); return false; }
            if (field == 1) {
                flight.origin = value;
                flight.has_origin = true;
            } else {
                flight.destination = value;
                flight.has_destination = true;
            }
        } else if (!reader.skip(wire)) {
            error = reader.error();
            return false;
        }
    }
    return true;
}

bool parse_extra(const std::uint8_t* data, std::size_t size, Flight& flight,
                 std::string& error) {
    Reader reader(data, size);
    while (!reader.done()) {
        std::uint32_t field = 0;
        std::uint8_t wire = 0;
        if (!next_field(reader, field, wire)) {
            error = reader.error().empty() ? "Invalid ExtraFlightInfo field tag" : reader.error();
            return false;
        }
        if (field == 1 || field == 2 || field == 4) {
            if (wire != 2) { error = "Wrong wire type in ExtraFlightInfo string"; return false; }
            std::string value;
            if (!reader.string(value)) { error = reader.error(); return false; }
            if (field == 1) {
                flight.flight_number = value;
                flight.has_flight_number = true;
            } else if (field == 2) {
                flight.registration = value;
                flight.has_registration = true;
            } else {
                flight.aircraft_type = value;
                flight.has_aircraft_type = true;
            }
        } else if (field == 3) {
            if (wire != 2) { error = "Wrong wire type for Route"; return false; }
            std::uint64_t nested_length = 0;
            if (!reader.varint(nested_length)) { error = reader.error(); return false; }
            if (nested_length > reader.remaining()) { error = "Length-delimited field exceeds message"; return false; }
            const std::uint8_t* nested_data = nullptr;
            if (!reader.bytes(static_cast<std::size_t>(nested_length), nested_data)) { error = reader.error(); return false; }
            if (!parse_route(nested_data, static_cast<std::size_t>(nested_length), flight, error)) return false;
        } else if (field == 14) {
            if (wire != 0) { error = "Wrong wire type for ICAO address"; return false; }
            std::uint64_t value = 0;
            if (!reader.varint(value)) { error = reader.error(); return false; }
            if (value > 0xFFFFFFU) { error = "ICAO address exceeds 24 bits"; return false; }
            flight.icao_address = static_cast<std::uint32_t>(value);
            flight.has_icao_address = true;
        } else if (!reader.skip(wire)) {
            error = reader.error();
            return false;
        }
    }
    return true;
}

bool parse_flight(const std::uint8_t* data, std::size_t size, Flight& flight,
                  std::string& error) {
    Reader reader(data, size);
    while (!reader.done()) {
        std::uint32_t field = 0;
        std::uint8_t wire = 0;
        if (!next_field(reader, field, wire)) {
            error = reader.error().empty() ? "Invalid Flight field tag" : reader.error();
            return false;
        }

        if (field == 2 || field == 3) {
            if (wire != 5) { error = "Wrong wire type for Flight coordinate"; return false; }
            std::uint32_t bits = 0;
            if (!reader.fixed32(bits)) { error = reader.error(); return false; }
            float value = 0.0F;
            std::memcpy(&value, &bits, sizeof(value));
            if (field == 2) {
                flight.latitude = value;
                flight.has_latitude = true;
            } else {
                flight.longitude = value;
                flight.has_longitude = true;
            }
        } else if (field == 1 || field == 4 || field == 5 || field == 6 ||
                   field == 9 || field == 10) {
            if (wire != 0) { error = "Wrong wire type for Flight varint"; return false; }
            std::uint64_t value = 0;
            if (!reader.varint(value)) { error = reader.error(); return false; }
            // flight_id — беззнаковый 32-бит: значение выше 2^31 допустимо и не должно отбрасывать весь ответ.
            if (field == 1) {
                if (value > 0xFFFFFFFFULL) { error = "flight_id exceeds 32 bits"; return false; }
                flight.flight_id = static_cast<std::uint32_t>(value);
                flight.has_flight_id = true;
                continue;
            }
            if (field != 10 && value > 0x7FFFFFFFULL && value < 0xFFFFFFFF80000000ULL) {
                error = "int32 field value out of range";
                return false;
            }
            const std::uint32_t raw_value = static_cast<std::uint32_t>(value);
            const std::int32_t signed_value = raw_value <= 0x7FFFFFFFU
                ? static_cast<std::int32_t>(raw_value)
                : static_cast<std::int32_t>(static_cast<std::int64_t>(raw_value) - 0x100000000LL);
            switch (field) {
            case 4: flight.track = signed_value; flight.has_track = true; break;
            case 5: flight.altitude = signed_value; flight.has_altitude = true; break;
            case 6: flight.speed = signed_value; flight.has_speed = true; break;
            case 9: flight.timestamp = signed_value; flight.has_timestamp = true; break;
            case 10: flight.on_ground = (value != 0); flight.has_on_ground = true; break;
            default: break;
            }
        } else if (field == 11) {
            if (wire != 2) { error = "Wrong wire type for callsign"; return false; }
            if (!reader.string(flight.callsign)) { error = reader.error(); return false; }
            flight.has_callsign = true;
        } else if (field == 13) {
            if (wire != 2) { error = "Wrong wire type for ExtraFlightInfo"; return false; }
            std::uint64_t nested_length = 0;
            if (!reader.varint(nested_length)) { error = reader.error(); return false; }
            if (nested_length > reader.remaining()) { error = "Length-delimited field exceeds message"; return false; }
            const std::uint8_t* nested_data = nullptr;
            if (!reader.bytes(static_cast<std::size_t>(nested_length), nested_data)) { error = reader.error(); return false; }
            if (!parse_extra(nested_data, static_cast<std::size_t>(nested_length), flight, error)) return false;
        } else if (!reader.skip(wire)) {
            error = reader.error();
            return false;
        }
    }
    return true;
}

bool parse_response_message(const std::uint8_t* data, std::size_t size,
                            LiveFeedResponse& output, std::string& error) {
    Reader reader(data, size);
    while (!reader.done()) {
        std::uint32_t field = 0;
        std::uint8_t wire = 0;
        if (!next_field(reader, field, wire)) {
            error = reader.error().empty() ? "Invalid LiveFeedResponse field tag" : reader.error();
            return false;
        }
        if (field == 1) {
            if (wire != 2) { error = "Wrong wire type for flights_list"; return false; }
            std::uint64_t nested_length = 0;
            if (!reader.varint(nested_length)) { error = reader.error(); return false; }
            if (nested_length > reader.remaining()) { error = "Length-delimited field exceeds message"; return false; }
            const std::uint8_t* nested_data = nullptr;
            if (!reader.bytes(static_cast<std::size_t>(nested_length), nested_data)) { error = reader.error(); return false; }
            Flight flight;
            if (!parse_flight(nested_data, static_cast<std::size_t>(nested_length), flight, error)) return false;
            output.flights.push_back(flight);
        } else if (field == 4) {
            if (wire != 0) { error = "Wrong wire type for server_time_ms"; return false; }
            if (!reader.varint(output.server_time_ms)) { error = reader.error(); return false; }
            output.has_server_time_ms = true;
        } else if (!reader.skip(wire)) {
            error = reader.error();
            return false;
        }
    }
    return true;
}

}  // namespace

bool parse_grpc_web(const std::uint8_t* data, std::size_t size,
                    LiveFeedResponse& output, std::string& error) {
    output = LiveFeedResponse{};
    error.clear();
    if (data == nullptr && size != 0) {
        error = "Null input buffer";
        return false;
    }

    std::size_t pos = 0;
    while (pos < size) {
        if (size - pos < 5) {
            error = "Truncated gRPC-Web frame header";
            output = LiveFeedResponse{};
            return false;
        }

        const std::uint8_t flag = data[pos];
        const std::uint32_t length =
            (static_cast<std::uint32_t>(data[pos + 1]) << 24U) |
            (static_cast<std::uint32_t>(data[pos + 2]) << 16U) |
            (static_cast<std::uint32_t>(data[pos + 3]) << 8U) |
            static_cast<std::uint32_t>(data[pos + 4]);
        pos += 5;

        if (static_cast<std::uint64_t>(length) > size - pos) {
            error = "gRPC-Web frame length exceeds remaining data";
            output = LiveFeedResponse{};
            return false;
        }

        const std::uint8_t* payload = data + pos;
        if (flag == 0x00) {
            if (output.has_trailer_frame) { error = "DATA frame after trailer"; output = LiveFeedResponse{}; return false; }
            if (!parse_response_message(payload, length, output, error)) {
                output = LiveFeedResponse{};
                return false;
            }
            output.has_data_frame = true;
        } else if (flag == 0x80) {
            if (!output.has_data_frame || output.has_trailer_frame) { error = "Invalid trailer frame order"; output = LiveFeedResponse{}; return false; }
            output.has_trailer_frame = true;
            output.grpc_status.assign(reinterpret_cast<const char*>(payload), length);
        } else {
            error = "Unsupported gRPC-Web frame flag";
            output = LiveFeedResponse{};
            return false;
        }
        pos += length;
    }

    if (!output.has_data_frame) {
        error = "No DATA frame found";
        output = LiveFeedResponse{};
        return false;
    }
    return true;
}

}  // namespace fr24
