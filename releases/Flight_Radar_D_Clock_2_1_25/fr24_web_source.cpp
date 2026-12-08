#include "fr24_web_source.h"

#include "fr24_device_id.h"
#include "fr24_request_encoder.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <sys/time.h>
#include <time.h>

namespace fr24 {
namespace {

constexpr char kUrl[] =
    "https://data-feed.flightradar24.com/fr24.feed.api.v1.Feed/LiveFeed";
constexpr char kUserAgent[] =
    "Mozilla/5.0 (X11; Linux x86_64; rv:150.0) Gecko/20100101 Firefox/150.0";
constexpr std::size_t kMaxResponseBytes = 24U * 1024U;       // потолок, а не выделяемый сразу размер
constexpr std::size_t kInitialResponseBytes = 6U * 1024U;    // старт, если сервер не прислал Content-Length (chunked)
const char* kAlpnProtocols[] = {"http/1.1", nullptr};

// Приёмник ответа с растущим буфером: память берётся по мере чтения (шаг ×1.5, кратно 1 КБ), а не одним
// блоком в 24 КБ при открытой TLS-сессии, где такого непрерывного куска в heap обычно нет.
class GrowBufferStream final : public Stream {
public:
    GrowBufferStream(std::size_t initial, std::size_t max_capacity) : max_(max_capacity) {
        if (initial > max_) initial = max_;
        if (initial != 0) {
            data_ = static_cast<std::uint8_t*>(std::malloc(initial));
            if (data_) capacity_ = initial; else alloc_failed_ = true;
        }
    }
    ~GrowBufferStream() override { std::free(data_); }
    GrowBufferStream(const GrowBufferStream&) = delete;
    GrowBufferStream& operator=(const GrowBufferStream&) = delete;

    int available() override { return 0; }
    int read() override { return -1; }
    int peek() override { return -1; }
    void flush() override {}

    std::size_t write(std::uint8_t value) override { return write(&value, 1); }

    std::size_t write(const std::uint8_t* src, std::size_t length) override {
        if (alloc_failed_ || overflow_ || (length != 0 && src == nullptr)) {
            setWriteError();
            return 0;
        }
        if (length > max_ - size_) {
            overflow_ = true;
            setWriteError();
            return 0;
        }
        if (length > capacity_ - size_) {
            std::size_t want = size_ + length;
            std::size_t grown = capacity_ + capacity_ / 2;
            if (grown < want) grown = want;
            grown = (grown + 1023U) & ~static_cast<std::size_t>(1023U);
            if (grown > max_) grown = max_;
            std::uint8_t* next = static_cast<std::uint8_t*>(std::realloc(data_, grown));
            if (!next) {   // большой шаг не поместился — пробуем ровно столько, сколько нужно (кратно 1 КБ)
                std::size_t exact = (want + 1023U) & ~static_cast<std::size_t>(1023U);
                if (exact > max_) exact = max_;
                if (exact < grown && exact >= want) {
                    next = static_cast<std::uint8_t*>(std::realloc(data_, exact));
                    if (next) grown = exact;
                }
            }
            if (!next) {
                alloc_failed_ = true;
                setWriteError();
                return 0;
            }
            data_ = next;
            capacity_ = grown;
        }
        if (length != 0) {
            std::memcpy(data_ + size_, src, length);
            size_ += length;
        }
        return length;
    }

    const std::uint8_t* data() const { return data_; }
    std::size_t size() const { return size_; }
    std::size_t capacity() const { return capacity_; }
    bool overflowed() const { return overflow_; }
    bool allocFailed() const { return alloc_failed_; }

private:
    std::uint8_t* data_ = nullptr;
    std::size_t max_;
    std::size_t capacity_ = 0;
    std::size_t size_ = 0;
    bool overflow_ = false;
    bool alloc_failed_ = false;
};

struct HttpSession {
    NetworkClientSecure client;
    HTTPClient http;
    ~HttpSession() {
        http.end();
        client.stop();
    }
};

bool makeDeviceId(char (&id)[40], std::string& error) {
    timeval tv{};
    if (gettimeofday(&tv, nullptr) != 0 || tv.tv_sec <= 0) {
        error = "system clock is unavailable";
        return false;
    }
    const std::uint64_t nowMs =
        static_cast<std::uint64_t>(tv.tv_sec) * 1000ULL +
        static_cast<std::uint64_t>(tv.tv_usec / 1000);
    std::uint8_t randomBytes[21]{};
    for (std::size_t i = 0; i < sizeof(randomBytes); ++i) {
        randomBytes[i] = static_cast<std::uint8_t>(esp_random());
    }
    std::size_t written = 0;
    const char* deviceError = nullptr;
    if (!make_device_id(nowMs, randomBytes, sizeof(randomBytes), id,
                        sizeof(id), written, &deviceError)) {
        error = deviceError ? deviceError : "device id generation failed";
        return false;
    }
    return true;
}

bool hasGrpcStatusZero(const std::string& trailers) {
    constexpr char kKey[] = "grpc-status:";
    constexpr std::size_t kKeyLength = sizeof(kKey) - 1;
    bool found = false;
    std::size_t start = 0;
    while (start < trailers.size()) {
        std::size_t end = trailers.find('\n', start);
        if (end == std::string::npos) end = trailers.size();
        std::size_t lineEnd = end;
        if (lineEnd > start && trailers[lineEnd - 1] == '\r') --lineEnd;
        bool matches = lineEnd - start >= kKeyLength;
        for (std::size_t i = 0; matches && i < kKeyLength; ++i) {
            char c = trailers[start + i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != kKey[i]) matches = false;
        }
        if (matches) {
            if (found) return false;
            found = true;
            std::size_t value = start + kKeyLength;
            while (value < lineEnd &&
                   (trailers[value] == ' ' || trailers[value] == '\t')) ++value;
            if (value >= lineEnd || value + 1 != lineEnd ||
                trailers[value] != '0') return false;
        }
        if (end == trailers.size()) break;
        start = end + 1;
    }
    return found;
}

}  // namespace

bool fetch_web_live_feed(float north, float south, float west, float east,
                         std::uint32_t limit, std::uint32_t max_age_seconds,
                         WebFeedResult& result, std::string& error) {
    result = WebFeedResult{};
    error.clear();

    if (time(nullptr) <= 1700000000) {
        error = "NTP time is not synchronized";
        return false;
    }

    LiveFeedRequestOptions options;
    options.north = north;
    options.south = south;
    options.west = west;
    options.east = east;
    options.limit = limit;
    options.max_age_seconds = max_age_seconds;

    std::uint8_t requestBody[192]{};
    std::size_t requestSize = 0;
    const char* encodeError = nullptr;
    if (!encode_live_feed_request(options, requestBody, sizeof(requestBody),
                                  requestSize, &encodeError)) {
        error = encodeError ? encodeError : "request encoding failed";
        return false;
    }

    char deviceId[40]{};
    if (!makeDeviceId(deviceId, error)) return false;

    HttpSession session;
    session.client.setTimeout(15000);
    session.client.setAlpnProtocols(kAlpnProtocols);
    session.client.useBuiltinCACertBundle();
    if (!session.http.begin(session.client, kUrl)) {
        error = "HTTP begin failed";
        return false;
    }
    session.http.setConnectTimeout(15000);
    session.http.setTimeout(20000);
    session.http.setReuse(false);
    session.http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    session.http.setUserAgent(kUserAgent);
    session.http.setAcceptEncoding("identity");
    session.http.addHeader("Accept", "*/*");
    session.http.addHeader("Content-Type", "application/grpc-web+proto");
    session.http.addHeader("X-User-Agent", "grpc-web-javascript/0.1");
    session.http.addHeader("X-Grpc-Web", "1");
    session.http.addHeader("fr24-device-id", deviceId);
    session.http.addHeader("fr24-platform", "web-25.061.0929");
    session.http.addHeader("x-envoy-retry-grpc-on", "unavailable");
    session.http.addHeader("DNT", "1");
    session.http.addHeader("Origin", "https://www.flightradar24.com");
    session.http.addHeader("Referer", "https://www.flightradar24.com/");
    session.http.addHeader("Accept-Language", "en-US,en;q=0.5");
    session.http.addHeader("Sec-Fetch-Dest", "empty");
    session.http.addHeader("Sec-Fetch-Mode", "cors");
    session.http.addHeader("Sec-Fetch-Site", "same-site");
    session.http.addHeader("Sec-GPC", "1");
    session.http.addHeader("TE", "trailers");
    const char* responseHeaders[] = {"Content-Type", "Transfer-Encoding"};
    session.http.collectHeaders(responseHeaders, 2);

    const unsigned long started = millis();
    const int httpCode = session.http.POST(requestBody, requestSize);
    result.elapsed_ms = millis() - started;
    result.http_code = httpCode;
    if (httpCode != HTTP_CODE_OK) {
        char statusError[24]{};
        std::snprintf(statusError, sizeof(statusError), "HTTP %d", httpCode);
        error = statusError;
        return false;
    }
    if (session.http.header("Content-Type").indexOf(
            "application/grpc-web+proto") < 0) {
        error = "unexpected Content-Type";
        return false;
    }

    const int declaredSize = session.http.getSize();
    if (declaredSize > static_cast<int>(kMaxResponseBytes)) {
        error = "response exceeds 24 KiB limit";
        return false;
    }
    // Размер известен — берём его; иначе стартуем с 6 КБ и растим по мере чтения (до 24 КБ).
    const std::size_t initialSize =
        (declaredSize > 0) ? static_cast<std::size_t>(declaredSize) : kInitialResponseBytes;
    GrowBufferStream sink(initialSize, kMaxResponseBytes);
    if (sink.allocFailed()) {
        char allocError[80]{};
        std::snprintf(allocError, sizeof(allocError),
                      "response buffer allocation failed (%u bytes)", (unsigned)initialSize);
        error = allocError;
        return false;
    }
    const int received = session.http.writeToStream(&sink);
    if (received < 0 || sink.overflowed() || sink.allocFailed() ||
        static_cast<std::size_t>(received) != sink.size() ||
        (declaredSize >= 0 &&
         static_cast<std::size_t>(declaredSize) != sink.size())) {
        char readError[128]{};
        std::snprintf(readError, sizeof(readError),
                      "response %s (received=%d, declared=%d, size=%u, capacity=%u)",
                      sink.allocFailed() ? "buffer grow failed" : "read failed or was truncated",
                      received, declaredSize, (unsigned)sink.size(), (unsigned)sink.capacity());
        error = readError;
        return false;
    }
    result.response_bytes = sink.size();

    LiveFeedResponse parsedResponse;
    std::string parseError;
    const unsigned long parseStarted = millis();
    const bool parsed = parse_grpc_web(sink.data(), sink.size(),
                                       parsedResponse, parseError);
    result.parse_ms = millis() - parseStarted;
    if (!parsed) {
        error = parseError.empty() ? "gRPC-Web parse failed" : parseError;
        return false;
    }
    if (!parsedResponse.has_trailer_frame ||
        !hasGrpcStatusZero(parsedResponse.grpc_status)) {
        error = "gRPC trailer status is missing or nonzero";
        return false;
    }

    result.server_time_ms = parsedResponse.server_time_ms;
    result.has_server_time_ms = parsedResponse.has_server_time_ms;
    result.flights.swap(parsedResponse.flights);
    return true;
}

}  // namespace fr24