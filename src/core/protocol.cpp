#include "core/protocol.h"

#include "core/crc32.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace glassdesk {

uint16_t readU16LE(std::span<const uint8_t> bytes) noexcept {
    return static_cast<uint16_t>(bytes[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(bytes[1]) << 8u);
}

uint32_t readU32LE(std::span<const uint8_t> bytes) noexcept {
    return static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8u) |
           (static_cast<uint32_t>(bytes[2]) << 16u) |
           (static_cast<uint32_t>(bytes[3]) << 24u);
}

uint64_t readU64LE(std::span<const uint8_t> bytes) noexcept {
    uint64_t value = 0;
    for (size_t index = 0; index < 8; ++index) {
        value |= static_cast<uint64_t>(bytes[index]) << (index * 8u);
    }
    return value;
}

int32_t readI24LE(std::span<const uint8_t> bytes) noexcept {
    uint32_t value = static_cast<uint32_t>(bytes[0]) |
                     (static_cast<uint32_t>(bytes[1]) << 8u) |
                     (static_cast<uint32_t>(bytes[2]) << 16u);
    if ((value & 0x00800000u) != 0) {
        value |= 0xff000000u;
    }
    return static_cast<int32_t>(value);
}

void writeU16LE(std::span<uint8_t> bytes, uint16_t value) noexcept {
    bytes[0] = static_cast<uint8_t>(value & 0xffu);
    bytes[1] = static_cast<uint8_t>((value >> 8u) & 0xffu);
}

void writeU32LE(std::span<uint8_t> bytes, uint32_t value) noexcept {
    bytes[0] = static_cast<uint8_t>(value & 0xffu);
    bytes[1] = static_cast<uint8_t>((value >> 8u) & 0xffu);
    bytes[2] = static_cast<uint8_t>((value >> 16u) & 0xffu);
    bytes[3] = static_cast<uint8_t>((value >> 24u) & 0xffu);
}

std::array<uint8_t, kXrealHidPayloadSize> serializeImuCommand(
    uint8_t command,
    std::span<const uint8_t> data) {
    if (data.size() > kImuMaxCommandDataSize) {
        throw std::invalid_argument("IMU command data exceeds one 64-byte HID report");
    }

    std::array<uint8_t, kXrealHidPayloadSize> packet{};
    const uint16_t length = static_cast<uint16_t>(data.size() + 3u);
    packet[0] = 0xaa;
    writeU16LE(std::span(packet).subspan(5, 2), length);
    packet[7] = command;
    if (!data.empty()) {
        std::copy_n(data.data(), data.size(), packet.begin() + 8);
    }
    const uint32_t checksum = crc32(std::span(packet.data() + 5, length));
    writeU32LE(std::span(packet).subspan(1, 4), checksum);
    return packet;
}

bool parseImuCommandPacket(
    std::span<const uint8_t> packet,
    ImuCommandPacket& result) {
    if (packet.size() < 8 || packet[0] != 0xaa) {
        return false;
    }

    const uint16_t length = readU16LE(packet.subspan(5, 2));
    if (length < 3 || static_cast<size_t>(length) + 5u > packet.size()) {
        return false;
    }

    const uint32_t expectedChecksum = readU32LE(packet.subspan(1, 4));
    const uint32_t actualChecksum = crc32(packet.subspan(5, length));
    if (expectedChecksum != actualChecksum) {
        return false;
    }

    const size_t dataLength = static_cast<size_t>(length) - 3u;
    result.command = packet[7];
    result.data.assign(packet.begin() + 8, packet.begin() + 8 + dataLength);
    return true;
}

std::array<uint8_t, kXrealHidPayloadSize> serializeMcuCommand(
    uint16_t command,
    std::span<const uint8_t> data,
    uint32_t requestId,
    uint32_t timestamp) {
    if (data.size() > kMcuMaxDataSize) {
        throw std::invalid_argument("MCU command data exceeds one 64-byte HID report");
    }

    std::array<uint8_t, kXrealHidPayloadSize> packet{};
    const uint16_t length = static_cast<uint16_t>(data.size() + 17u);
    packet[0] = 0xfd;
    writeU16LE(std::span(packet).subspan(5, 2), length);
    writeU32LE(std::span(packet).subspan(7, 4), requestId);
    writeU32LE(std::span(packet).subspan(11, 4), timestamp);
    writeU16LE(std::span(packet).subspan(15, 2), command);
    if (!data.empty()) {
        std::copy_n(data.data(), data.size(), packet.begin() + 22);
    }

    const uint32_t checksum = crc32(std::span(packet.data() + 5, length));
    writeU32LE(std::span(packet).subspan(1, 4), checksum);
    return packet;
}

bool parseMcuPacket(
    std::span<const uint8_t> packet,
    McuPacket& result) {
    if (packet.size() < 22 || packet[0] != 0xfd) {
        return false;
    }

    const uint16_t length = readU16LE(packet.subspan(5, 2));
    if (length < 17 || static_cast<size_t>(length) + 5u > packet.size()) {
        return false;
    }

    const uint32_t expectedChecksum = readU32LE(packet.subspan(1, 4));
    const uint32_t actualChecksum = crc32(packet.subspan(5, length));
    if (expectedChecksum != actualChecksum) {
        return false;
    }

    result.command = readU16LE(packet.subspan(15, 2));
    result.requestId = readU32LE(packet.subspan(7, 4));
    result.timestamp = readU32LE(packet.subspan(11, 4));
    const size_t dataLength = static_cast<size_t>(length) - 17u;
    result.data.assign(packet.begin() + 22, packet.begin() + 22 + dataLength);
    return true;
}

bool parseImuSensorReport(
    std::span<const uint8_t> report,
    ImuSensorSample& result) noexcept {
    // Signature 01 02. Bytes 2-3 are skipped by the reference implementation and are
    // believed to contain temperature data. The first parsed field starts at byte 4.
    if (report.size() < 42 || report[0] != 0x01 || report[1] != 0x02) {
        return false;
    }

    result = {};
    result.timestampRaw = readU64LE(report.subspan(4, 8));

    result.gyroMul = readU16LE(report.subspan(12, 2));
    result.gyroDiv = readU32LE(report.subspan(14, 4));
    result.gyroRaw[0] = readI24LE(report.subspan(18, 3));
    result.gyroRaw[1] = readI24LE(report.subspan(21, 3));
    result.gyroRaw[2] = readI24LE(report.subspan(24, 3));

    result.accelMul = readU16LE(report.subspan(27, 2));
    result.accelDiv = readU32LE(report.subspan(29, 4));
    result.accelRaw[0] = readI24LE(report.subspan(33, 3));
    result.accelRaw[1] = readI24LE(report.subspan(36, 3));
    result.accelRaw[2] = readI24LE(report.subspan(39, 3));

    if (result.gyroDiv != 0) {
        for (size_t axis = 0; axis < 3; ++axis) {
            result.gyroScaled[axis] =
                static_cast<float>(result.gyroRaw[axis]) *
                static_cast<float>(result.gyroMul) /
                static_cast<float>(result.gyroDiv);
        }
    }
    if (result.accelDiv != 0) {
        for (size_t axis = 0; axis < 3; ++axis) {
            result.accelScaled[axis] =
                static_cast<float>(result.accelRaw[axis]) *
                static_cast<float>(result.accelMul) /
                static_cast<float>(result.accelDiv);
        }
    }
    return true;
}

} // namespace glassdesk
