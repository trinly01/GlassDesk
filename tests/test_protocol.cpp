#include "core/crc32.h"
#include "core/protocol.h"

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expression);
        ++failures;
    }
}

#define CHECK(condition) check((condition), #condition, __LINE__)

void put16(std::vector<uint8_t>& data, size_t offset, uint16_t value) {
    data[offset] = static_cast<uint8_t>(value & 0xff);
    data[offset + 1] = static_cast<uint8_t>(value >> 8);
}

void put32(std::vector<uint8_t>& data, size_t offset, uint32_t value) {
    for (size_t index = 0; index < 4; ++index) {
        data[offset + index] = static_cast<uint8_t>(value >> (index * 8));
    }
}

void put64(std::vector<uint8_t>& data, size_t offset, uint64_t value) {
    for (size_t index = 0; index < 8; ++index) {
        data[offset + index] = static_cast<uint8_t>(value >> (index * 8));
    }
}

void putI24(std::vector<uint8_t>& data, size_t offset, int32_t value) {
    const uint32_t bits = static_cast<uint32_t>(value) & 0x00ffffffu;
    data[offset] = static_cast<uint8_t>(bits);
    data[offset + 1] = static_cast<uint8_t>(bits >> 8);
    data[offset + 2] = static_cast<uint8_t>(bits >> 16);
}

void testCrc32() {
    const std::string input = "123456789";
    const uint32_t value = glassdesk::crc32(
        std::span(reinterpret_cast<const uint8_t*>(input.data()), input.size()));
    CHECK(value == 0xcbf43926u);
}

void testImuCommandSerialization() {
    const uint8_t start = 1;
    const auto packet = glassdesk::serializeImuCommand(
        glassdesk::kImuCommandStreamControl,
        std::span<const uint8_t>(&start, 1));

    CHECK(packet[0] == 0xaa);
    CHECK(packet[1] == 0xc5);
    CHECK(packet[2] == 0xd1);
    CHECK(packet[3] == 0x21);
    CHECK(packet[4] == 0x42);
    CHECK(packet[5] == 0x04);
    CHECK(packet[6] == 0x00);
    CHECK(packet[7] == glassdesk::kImuCommandStreamControl);
    CHECK(packet[8] == 0x01);

    glassdesk::ImuCommandPacket parsed;
    CHECK(glassdesk::parseImuCommandPacket(packet, parsed));
    CHECK(parsed.command == glassdesk::kImuCommandStreamControl);
    CHECK(parsed.data.size() == 1);
    CHECK(parsed.data[0] == 0x01);

    auto corrupted = packet;
    corrupted[8] = 0;
    CHECK(!glassdesk::parseImuCommandPacket(corrupted, parsed));
}

void testMcuCommandSerialization() {
    const auto packet = glassdesk::serializeMcuCommand(
        glassdesk::kMcuCommandReadDisplayMode, {});

    CHECK(packet[0] == 0xfd);
    CHECK(packet[1] == 0x71);
    CHECK(packet[2] == 0x2a);
    CHECK(packet[3] == 0xca);
    CHECK(packet[4] == 0xd1);
    CHECK(packet[5] == 0x11);
    CHECK(packet[6] == 0x00);
    CHECK(packet[7] == 0x37);
    CHECK(packet[8] == 0x13);
    CHECK(packet[15] == 0x07);
    CHECK(packet[16] == 0x00);

    glassdesk::McuPacket parsed;
    CHECK(glassdesk::parseMcuPacket(packet, parsed));
    CHECK(parsed.command == glassdesk::kMcuCommandReadDisplayMode);
    CHECK(parsed.requestId == 0x1337);
    CHECK(parsed.data.empty());
}

void testSensorParser() {
    std::vector<uint8_t> report(64, 0);
    report[0] = 0x01;
    report[1] = 0x02;
    put64(report, 4, 123456789);
    put16(report, 12, 100);
    put32(report, 14, 10);
    putI24(report, 18, 3);
    putI24(report, 21, -2);
    putI24(report, 24, 1);
    put16(report, 27, 200);
    put32(report, 29, 100);
    putI24(report, 33, 50);
    putI24(report, 36, -25);
    putI24(report, 39, 0);

    glassdesk::ImuSensorSample sample;
    CHECK(glassdesk::parseImuSensorReport(report, sample));
    CHECK(sample.timestampRaw == 123456789);
    CHECK(sample.gyroRaw[0] == 3);
    CHECK(sample.gyroRaw[1] == -2);
    CHECK(sample.gyroRaw[2] == 1);
    CHECK(sample.gyroScaled[0] == 30.0f);
    CHECK(sample.gyroScaled[1] == -20.0f);
    CHECK(sample.accelRaw[0] == 50);
    CHECK(sample.accelRaw[1] == -25);
    CHECK(sample.accelScaled[0] == 100.0f);
    CHECK(sample.accelScaled[1] == -50.0f);

    report[0] = 0;
    CHECK(!glassdesk::parseImuSensorReport(report, sample));
}

} // namespace

int main() {
    testCrc32();
    testImuCommandSerialization();
    testMcuCommandSerialization();
    testSensorParser();

    if (failures == 0) {
        std::puts("protocol tests passed");
        return 0;
    }
    std::fprintf(stderr, "%d protocol test(s) failed\n", failures);
    return 1;
}
