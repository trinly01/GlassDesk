#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace glassdesk {

constexpr uint16_t kXrealVendorId = 0x3318;
constexpr uint16_t kXrealAirPid = 0x0424;
constexpr uint16_t kXrealAir2Pid = 0x0428;
constexpr uint16_t kXrealAir2UltraPid = 0x0426;
constexpr uint16_t kXrealAir2ProPid = 0x0432;

constexpr uint8_t kImuCommandCalibrationLength = 0x14;
constexpr uint8_t kImuCommandCalibrationSegment = 0x15;
constexpr uint8_t kImuCommandStreamControl = 0x19;
constexpr uint8_t kImuCommandStaticId = 0x1a;

constexpr uint16_t kMcuCommandReadDisplayMode = 0x0007;
constexpr uint16_t kMcuCommandReadGlassId = 0x0015;

constexpr size_t kXrealHidPayloadSize = 64;
constexpr size_t kMcuMaxDataSize = 42;
constexpr size_t kImuMaxCommandDataSize = 56;

uint16_t readU16LE(std::span<const uint8_t> bytes) noexcept;
uint32_t readU32LE(std::span<const uint8_t> bytes) noexcept;
uint64_t readU64LE(std::span<const uint8_t> bytes) noexcept;
int32_t readI24LE(std::span<const uint8_t> bytes) noexcept;

void writeU16LE(std::span<uint8_t> bytes, uint16_t value) noexcept;
void writeU32LE(std::span<uint8_t> bytes, uint32_t value) noexcept;

struct ImuCommandPacket {
    uint8_t command = 0;
    std::vector<uint8_t> data;
};

std::array<uint8_t, kXrealHidPayloadSize> serializeImuCommand(
    uint8_t command,
    std::span<const uint8_t> data);

bool parseImuCommandPacket(
    std::span<const uint8_t> packet,
    ImuCommandPacket& result);

struct McuPacket {
    uint16_t command = 0;
    uint32_t requestId = 0;
    uint32_t timestamp = 0;
    std::vector<uint8_t> data;
};

std::array<uint8_t, kXrealHidPayloadSize> serializeMcuCommand(
    uint16_t command,
    std::span<const uint8_t> data,
    uint32_t requestId = 0x1337,
    uint32_t timestamp = 0);

bool parseMcuPacket(
    std::span<const uint8_t> packet,
    McuPacket& result);

struct ImuSensorSample {
    uint64_t timestampRaw = 0;
    uint16_t gyroMul = 0;
    uint32_t gyroDiv = 1;
    int32_t gyroRaw[3] = {};
    uint16_t accelMul = 0;
    uint32_t accelDiv = 1;
    int32_t accelRaw[3] = {};

    // Convenience scaled channels before axis remapping or calibration. Gyro is in
    // degrees/second according to the reference-driver interpretation; accel is in g.
    float gyroScaled[3] = {};
    float accelScaled[3] = {};
};

bool parseImuSensorReport(
    std::span<const uint8_t> report,
    ImuSensorSample& result) noexcept;

} // namespace glassdesk
