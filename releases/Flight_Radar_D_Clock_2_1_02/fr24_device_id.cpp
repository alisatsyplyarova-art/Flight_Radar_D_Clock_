#include "fr24_device_id.h"

#include <limits>

namespace fr24 {
namespace {

constexpr char kBase32Digits[] = "0123456789abcdefghijklmnopqrstuv";
constexpr char kNanoIdAlphabet[] =
    "useandom-26T198340PX75pxJACKVERYMINDBUSHWOLF_GQZbfghjklqvwyzrict";
constexpr std::size_t kNanoIdLength = 21;
static_assert(sizeof(kBase32Digits) - 1 == 32, "base32 alphabet size mismatch");
static_assert(sizeof(kNanoIdAlphabet) - 1 == 64, "nanoid alphabet size mismatch");

bool fail(const char** error, const char* message) {
    if (error != nullptr) *error = message;
    return false;
}

}  // namespace

bool make_device_id(std::uint64_t now_ms,
                    const std::uint8_t* random_bytes,
                    std::size_t random_size,
                    char* output,
                    std::size_t capacity,
                    std::size_t& written,
                    const char** error) {
    written = 0;
    if (error != nullptr) *error = nullptr;
    if (random_bytes == nullptr || random_size != kNanoIdLength) {
        return fail(error, "Expected exactly 21 random bytes");
    }
    if (output == nullptr) return fail(error, "Output buffer is null");

    char timestamp_digits[13] = {};
    std::size_t timestamp_length = 0;
    do {
        timestamp_digits[timestamp_length++] =
            kBase32Digits[static_cast<std::size_t>(now_ms & 31U)];
        now_ms >>= 5U;
    } while (now_ms != 0 && timestamp_length < sizeof(timestamp_digits));
    if (now_ms != 0) return fail(error, "Timestamp does not fit base32 buffer");

    const std::size_t required = 4 + timestamp_length + 1 + kNanoIdLength;
    if (capacity <= required) return fail(error, "Output buffer is too small");

    std::size_t pos = 0;
    output[pos++] = 'w';
    output[pos++] = 'e';
    output[pos++] = 'b';
    output[pos++] = '-';
    while (timestamp_length != 0) output[pos++] = timestamp_digits[--timestamp_length];
    output[pos++] = '-';
    for (std::size_t i = kNanoIdLength; i > 0; --i) {
        output[pos++] = kNanoIdAlphabet[random_bytes[i - 1] & 63U];
    }
    output[pos] = '\0';
    written = pos;
    return true;
}

}  // namespace fr24
