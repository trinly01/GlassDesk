#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace glassdesk {

struct HidDeviceInfo {
    std::wstring path;
    std::wstring manufacturer;
    std::wstring product;
    std::wstring serialNumber;

    uint16_t vendorId = 0;
    uint16_t productId = 0;
    uint16_t versionNumber = 0;

    // Inferred from the device path (usually mi_03/mi_04 on USB composite devices).
    // It is a strong hint, not proof of function.
    std::optional<int> interfaceNumber;

    uint16_t usagePage = 0;
    uint16_t usage = 0;
    uint16_t inputReportByteLength = 0;
    uint16_t outputReportByteLength = 0;
    uint16_t featureReportByteLength = 0;

    bool openSucceeded = false;
    unsigned long openError = 0;
};

std::vector<HidDeviceInfo> enumerateHidDevices();
std::optional<int> inferInterfaceNumberFromPath(const std::wstring& path);

} // namespace glassdesk
