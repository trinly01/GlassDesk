#include "hid/hid_enumeration.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cwctype>
#include <cwchar>
#include <vector>

#include <windows.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <setupapi.h>

namespace glassdesk {
namespace {

std::wstring lowercase(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return value;
}

std::optional<uint16_t> parseHexField(const std::wstring& lowerPath, const wchar_t* key) {
    const size_t position = lowerPath.find(key);
    if (position == std::wstring::npos) {
        return std::nullopt;
    }
    const size_t start = position + 4;
    if (start + 4 > lowerPath.size()) {
        return std::nullopt;
    }
    for (size_t index = 0; index < 4; ++index) {
        if (!std::iswxdigit(lowerPath[start + index])) {
            return std::nullopt;
        }
    }
    const std::wstring digits = lowerPath.substr(start, 4);
    return static_cast<uint16_t>(std::wcstoul(digits.c_str(), nullptr, 16));
}

void readString(HANDLE handle, BOOLEAN(WINAPI* getter)(HANDLE, PVOID, ULONG), std::wstring& output) {
    wchar_t buffer[256]{};
    if (getter(handle, buffer, sizeof(buffer))) {
        output = buffer;
    }
}

} // namespace

std::optional<int> inferInterfaceNumberFromPath(const std::wstring& path) {
    const std::wstring lowerPath = lowercase(path);
    const size_t position = lowerPath.find(L"mi_");
    if (position == std::wstring::npos || position + 5 > lowerPath.size()) {
        return std::nullopt;
    }
    const wchar_t* begin = lowerPath.c_str() + position + 3;
    if (!std::iswxdigit(begin[0]) || !std::iswxdigit(begin[1])) {
        return std::nullopt;
    }
    return static_cast<int>(std::wcstoul(begin, nullptr, 16));
}

std::vector<HidDeviceInfo> enumerateHidDevices() {
    GUID hidGuid{};
    HidD_GetHidGuid(&hidGuid);

    HDEVINFO deviceInfoSet = SetupDiGetClassDevsW(
        &hidGuid,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (deviceInfoSet == INVALID_HANDLE_VALUE) {
        return {};
    }

    std::vector<HidDeviceInfo> result;
    SP_DEVICE_INTERFACE_DATA interfaceData{};
    interfaceData.cbSize = sizeof(interfaceData);

    for (DWORD index = 0;
         SetupDiEnumDeviceInterfaces(deviceInfoSet, nullptr, &hidGuid, index, &interfaceData);
         ++index) {
        DWORD requiredSize = 0;
        SetupDiGetDeviceInterfaceDetailW(
            deviceInfoSet, &interfaceData, nullptr, 0, &requiredSize, nullptr);
        if (requiredSize == 0) {
            continue;
        }

        std::vector<uint8_t> detailStorage(requiredSize);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailStorage.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(
                deviceInfoSet, &interfaceData, detail, requiredSize, nullptr, nullptr)) {
            continue;
        }

        HidDeviceInfo info;
        info.path = detail->DevicePath;
        info.interfaceNumber = inferInterfaceNumberFromPath(info.path);

        const std::wstring lowerPath = lowercase(info.path);
        if (const auto vid = parseHexField(lowerPath, L"vid_")) {
            info.vendorId = *vid;
        }
        if (const auto pid = parseHexField(lowerPath, L"pid_")) {
            info.productId = *pid;
        }

        HANDLE handle = CreateFileW(
            info.path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            handle = CreateFileW(
                info.path.c_str(),
                0,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                0,
                nullptr);
        }

        if (handle == INVALID_HANDLE_VALUE) {
            info.openError = GetLastError();
            result.push_back(std::move(info));
            continue;
        }

        info.openSucceeded = true;
        HIDD_ATTRIBUTES attributes{};
        attributes.Size = sizeof(attributes);
        if (HidD_GetAttributes(handle, &attributes)) {
            info.vendorId = attributes.VendorID;
            info.productId = attributes.ProductID;
            info.versionNumber = attributes.VersionNumber;
        }

        readString(handle, &HidD_GetManufacturerString, info.manufacturer);
        readString(handle, &HidD_GetProductString, info.product);
        readString(handle, &HidD_GetSerialNumberString, info.serialNumber);

        PHIDP_PREPARSED_DATA preparsedData = nullptr;
        if (HidD_GetPreparsedData(handle, &preparsedData)) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(preparsedData, &caps) == HIDP_STATUS_SUCCESS) {
                info.usagePage = caps.UsagePage;
                info.usage = caps.Usage;
                info.inputReportByteLength = caps.InputReportByteLength;
                info.outputReportByteLength = caps.OutputReportByteLength;
                info.featureReportByteLength = caps.FeatureReportByteLength;
            }
            HidD_FreePreparsedData(preparsedData);
        }

        CloseHandle(handle);
        result.push_back(std::move(info));
    }

    SetupDiDestroyDeviceInfoList(deviceInfoSet);
    return result;
}

} // namespace glassdesk
