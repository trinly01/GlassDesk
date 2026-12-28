#include "hid/xreal_device.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>
#include <system_error>

#include <windows.h>

namespace glassdesk {
namespace {

void writePayload64WithReportId(
    HidDevice& device,
    uint16_t outputReportByteLength,
    const std::array<uint8_t, kXrealHidPayloadSize>& payload) {
    // Windows HID writes require the leading report ID byte even for unnumbered
    // reports. This was a Windows-only failure mode in the Rust reference driver.
    const size_t reportSize = std::max<size_t>(outputReportByteLength, kXrealHidPayloadSize + 1);
    std::vector<uint8_t> report(reportSize, 0);
    report[0] = 0x00;
    std::copy(payload.begin(), payload.end(), report.begin() + 1);
    device.writeReport(report);
}

std::vector<uint8_t> normalizeReport(const uint8_t* data, size_t size) {
    std::vector<uint8_t> report(data, data + size);
    // Some Windows HID stacks expose the unnumbered report ID as a leading zero;
    // others do not. Valid XREAL payloads start with 0xaa, 0xfd, or 0x01, never 0x00.
    if (!report.empty() && report[0] == 0x00) {
        report.erase(report.begin());
    }
    return report;
}

[[noreturn]] void throwTimeout(const char* what) {
    throw std::system_error(
        static_cast<int>(ERROR_TIMEOUT), std::system_category(), what);
}

} // namespace

XrealHidTopology findXrealAir2Pro(const std::vector<HidDeviceInfo>& devices) {
    XrealHidTopology result;
    for (const HidDeviceInfo& device : devices) {
        if (device.vendorId != kXrealVendorId || device.productId != kXrealAir2ProPid) {
            continue;
        }
        result.devices.push_back(device);
        if (device.interfaceNumber == 3 && !result.imu) {
            result.imu = device;
        }
        if (device.interfaceNumber == 4 && !result.mcu) {
            result.mcu = device;
        }
    }
    return result;
}

XrealMcuChannel::XrealMcuChannel(const HidDeviceInfo& info)
    : info_(info), device_(HidDevice::open(info.path)) {}

McuPacket XrealMcuChannel::runCommand(
    uint16_t command,
    std::span<const uint8_t> data,
    uint32_t timeoutMs) {
    writePayload64WithReportId(device_, info_.outputReportByteLength, serializeMcuCommand(command, data));

    const size_t inputSize = std::max<size_t>(info_.inputReportByteLength, kXrealHidPayloadSize);
    std::vector<uint8_t> raw(inputSize, 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    int unrelatedPackets = 0;
    while (std::chrono::steady_clock::now() < deadline && unrelatedPackets < 64) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            break;
        }
        size_t bytesRead = 0;
        if (!device_.readReport(raw, bytesRead, static_cast<uint32_t>(remaining.count()))) {
            break;
        }
        const std::vector<uint8_t> report = normalizeReport(raw.data(), bytesRead);
        McuPacket packet;
        if (parseMcuPacket(report, packet) && packet.command == command) {
            return packet;
        }
        ++unrelatedPackets;
    }
    if (unrelatedPackets >= 64) {
        throw std::runtime_error("received too many unrelated XREAL MCU packets");
    }
    throwTimeout("XREAL MCU command timeout");
}

XrealImuChannel::XrealImuChannel(const HidDeviceInfo& info)
    : info_(info), device_(HidDevice::open(info.path)) {}

void XrealImuChannel::writePayload64(
    const std::array<uint8_t, kXrealHidPayloadSize>& payload) {
    writePayload64WithReportId(device_, info_.outputReportByteLength, payload);
}

ImuCommandPacket XrealImuChannel::runCommand(
    uint8_t command,
    std::span<const uint8_t> data,
    uint32_t timeoutMs) {
    writePayload64(serializeImuCommand(command, data));

    const size_t inputSize = std::max<size_t>(info_.inputReportByteLength, kXrealHidPayloadSize);
    std::vector<uint8_t> raw(inputSize, 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    int unrelatedPackets = 0;
    while (std::chrono::steady_clock::now() < deadline && unrelatedPackets < 64) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            break;
        }
        size_t bytesRead = 0;
        if (!device_.readReport(raw, bytesRead, static_cast<uint32_t>(remaining.count()))) {
            break;
        }
        const std::vector<uint8_t> report = normalizeReport(raw.data(), bytesRead);
        ImuCommandPacket packet;
        if (parseImuCommandPacket(report, packet) && packet.command == command) {
            return packet;
        }
        // Sensor reports at ~1 kHz can surround a stop-command acknowledgement. They
        // are expected noise during command round trips and do not consume the small
        // unrelated-packet budget.
        const bool sensorReport = report.size() >= 2 && report[0] == 0x01 && report[1] == 0x02;
        if (!sensorReport) {
            ++unrelatedPackets;
        }
    }
    if (unrelatedPackets >= 64) {
        throw std::runtime_error("received too many unrelated XREAL IMU packets");
    }
    throwTimeout("XREAL IMU command timeout");
}

std::vector<uint8_t> XrealImuChannel::readCalibrationBlob(uint32_t timeoutMs) {
    const ImuCommandPacket lengthResponse = runCommand(
        kImuCommandCalibrationLength, {}, timeoutMs);
    if (lengthResponse.data.size() < 4) {
        throw std::runtime_error("calibration length response was shorter than 4 bytes");
    }

    const uint32_t expectedLength = readU32LE(
        std::span<const uint8_t>(lengthResponse.data.data(), 4));
    if (expectedLength == 0 || expectedLength > 1024u * 1024u) {
        throw std::runtime_error("implausible calibration blob length");
    }

    std::vector<uint8_t> calibration;
    calibration.reserve(expectedLength);
    for (uint32_t segment = 0; calibration.size() < expectedLength && segment < 8192; ++segment) {
        const ImuCommandPacket part = runCommand(
            kImuCommandCalibrationSegment, {}, timeoutMs);
        if (part.data.empty()) {
            throw std::runtime_error("calibration segment response was empty");
        }
        calibration.insert(calibration.end(), part.data.begin(), part.data.end());
    }

    if (calibration.size() < expectedLength) {
        throw std::runtime_error("calibration blob incomplete after segment limit");
    }
    calibration.resize(expectedLength);
    return calibration;
}

bool XrealImuChannel::readReport(std::vector<uint8_t>& report, uint32_t timeoutMs) {
    const size_t inputSize = std::max<size_t>(info_.inputReportByteLength, kXrealHidPayloadSize);
    std::vector<uint8_t> raw(inputSize, 0);
    size_t bytesRead = 0;
    if (!device_.readReport(raw, bytesRead, timeoutMs)) {
        return false;
    }
    report = normalizeReport(raw.data(), bytesRead);
    return true;
}

} // namespace glassdesk
