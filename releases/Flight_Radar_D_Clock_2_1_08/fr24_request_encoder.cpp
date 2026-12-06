#include "fr24_request_encoder.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace fr24 {
namespace {

static_assert(sizeof(float) == sizeof(std::uint32_t), "Protobuf float must be 32-bit");

class Writer {
public:
    Writer(std::uint8_t* data, std::size_t capacity)
        : data_(data), capacity_(capacity), size_(0), ok_(data != nullptr || capacity == 0) {}

    bool ok() const { return ok_; }
    std::size_t size() const { return size_; }

    bool byte(std::uint8_t value) {
        if (!reserve(1)) return false;
        data_[size_++] = value;
        return true;
    }

    bool raw(const std::uint8_t* source, std::size_t length) {
        if (length != 0 && source == nullptr) return fail();
        if (!reserve(length)) return false;
        if (length != 0) {
            std::memcpy(data_ + size_, source, length);
            size_ += length;
        }
        return true;
    }

    bool varint(std::uint64_t value) {
        while (value >= 0x80U) {
            if (!byte(static_cast<std::uint8_t>((value & 0x7FU) | 0x80U))) return false;
            value >>= 7U;
        }
        return byte(static_cast<std::uint8_t>(value));
    }

    bool tag(std::uint32_t field, std::uint8_t wire) {
        return varint((static_cast<std::uint64_t>(field) << 3U) | wire);
    }

    bool fixed32_field(std::uint32_t field, float value) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return tag(field, 5) && byte(static_cast<std::uint8_t>(bits)) &&
               byte(static_cast<std::uint8_t>(bits >> 8U)) &&
               byte(static_cast<std::uint8_t>(bits >> 16U)) &&
               byte(static_cast<std::uint8_t>(bits >> 24U));
    }

    bool bytes_field(std::uint32_t field, const std::uint8_t* data,
                     std::size_t length) {
        return tag(field, 2) && varint(length) && raw(data, length);
    }

    bool string_field(std::uint32_t field, const char* value, std::size_t length) {
        return bytes_field(field, reinterpret_cast<const std::uint8_t*>(value), length);
    }

private:
    bool reserve(std::size_t length) {
        if (!ok_ || length > capacity_ - size_) return fail();
        return true;
    }

    bool fail() {
        ok_ = false;
        return false;
    }

    std::uint8_t* data_;
    std::size_t capacity_;
    std::size_t size_;
    bool ok_;
};

bool encode_boundaries(const LiveFeedRequestOptions& o,
                       std::uint8_t* output, std::size_t capacity,
                       std::size_t& size) {
    Writer writer(output, capacity);
    if (!writer.fixed32_field(1, o.north) ||
        !writer.fixed32_field(2, o.south) ||
        !writer.fixed32_field(3, o.west) ||
        !writer.fixed32_field(4, o.east)) return false;
    size = writer.size();
    return true;
}

bool packed_enum_range(Writer& writer, std::uint32_t field,
                       std::uint32_t count) {
    if (!writer.tag(field, 2) || !writer.varint(count)) return false;
    for (std::uint32_t value = 0; value < count; ++value) {
        if (!writer.varint(value)) return false;
    }
    return true;
}

bool encode_settings(std::uint8_t* output, std::size_t capacity,
                     std::size_t& size) {
    Writer writer(output, capacity);
    if (!packed_enum_range(writer, 1, 10) ||
        !packed_enum_range(writer, 2, 12) ||
        !writer.tag(3, 0) || !writer.varint(3) ||
        !writer.tag(4, 0) || !writer.varint(0)) return false;
    size = writer.size();
    return true;
}

bool encode_field_mask(std::uint8_t* output, std::size_t capacity,
                       std::size_t& size) {
    Writer writer(output, capacity);
    // This order matches the captured fr24==0.4.2 request vector. FieldMask
    // path ordering is semantically irrelevant; all four required paths remain.
    if (!writer.string_field(1, "route", 5) ||
        !writer.string_field(1, "reg", 3) ||
        !writer.string_field(1, "flight", 6) ||
        !writer.string_field(1, "type", 4) ||
        !writer.string_field(1, "icao_address", 12)) return false;
    size = writer.size();
    return true;
}

bool set_error(const char** error, const char* message) {
    if (error != nullptr) *error = message;
    return false;
}

}  // namespace

bool encode_live_feed_request(const LiveFeedRequestOptions& options,
                              std::uint8_t* output,
                              std::size_t capacity,
                              std::size_t& output_size,
                              const char** error) {
    output_size = 0;
    if (error != nullptr) *error = nullptr;
    if (output == nullptr || capacity < 5) {
        return set_error(error, "Output buffer is null or smaller than frame header");
    }
    if (!std::isfinite(options.north) || !std::isfinite(options.south) ||
        !std::isfinite(options.west) || !std::isfinite(options.east) ||
        options.north < -90.0F || options.north > 90.0F ||
        options.south < -90.0F || options.south > 90.0F ||
        options.south > options.north ||
        options.west < -180.0F || options.west > 180.0F ||
        options.east < -180.0F || options.east > 180.0F) {
        return set_error(error, "Invalid geographic bounds");
    }
    if (options.limit == 0 || options.limit > 1500) {
        return set_error(error, "Unauthenticated LiveFeed limit must be 1..1500");
    }
    if (options.max_age_seconds > static_cast<std::uint32_t>(
            std::numeric_limits<std::int32_t>::max())) {
        return set_error(error, "maxage exceeds int32 range");
    }

    std::uint8_t bounds[24] = {};
    std::uint8_t settings[32] = {};
    std::uint8_t field_mask[48] = {};
    std::size_t bounds_size = 0;
    std::size_t settings_size = 0;
    std::size_t field_mask_size = 0;
    if (!encode_boundaries(options, bounds, sizeof(bounds), bounds_size) ||
        !encode_settings(settings, sizeof(settings), settings_size) ||
        !encode_field_mask(field_mask, sizeof(field_mask), field_mask_size)) {
        return set_error(error, "Internal protobuf submessage buffer too small");
    }

    Writer message(output + 5, capacity - 5);
    if (!message.bytes_field(1, bounds, bounds_size) ||
        !message.bytes_field(2, settings, settings_size) ||
        !message.tag(6, 0) || !message.varint(0) ||
        !message.tag(7, 0) || !message.varint(options.limit) ||
        !message.tag(8, 0) || !message.varint(options.max_age_seconds) ||
        !message.tag(9, 0) || !message.varint(0) ||
        !message.bytes_field(10, field_mask, field_mask_size)) {
        return set_error(error, "Output buffer is too small for request frame");
    }
    if (message.size() > std::numeric_limits<std::uint32_t>::max()) {
        return set_error(error, "Protobuf request exceeds gRPC-Web frame limit");
    }

    const auto length = static_cast<std::uint32_t>(message.size());
    output[0] = 0x00;
    output[1] = static_cast<std::uint8_t>(length >> 24U);
    output[2] = static_cast<std::uint8_t>(length >> 16U);
    output[3] = static_cast<std::uint8_t>(length >> 8U);
    output[4] = static_cast<std::uint8_t>(length);
    output_size = static_cast<std::size_t>(length) + 5;
    return true;
}

}  // namespace fr24
