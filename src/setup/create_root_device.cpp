// Creates a root-enumerated device node for the virtual display driver and
// binds the driver to it - the programmatic equivalent of devcon install.
// Must run elevated.
//
//   createdevice.exe <inf-path> <hardware-id> <description>
//
// Uses the documented SetupAPI sequence: create a device info element in the
// Display class, register it as a root-enumerated device, then let
// UpdateDriverForPlugAndPlayDevices bind the matching driver package.

#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")

// Display device class GUID {4D36E968-E325-11CE-BFC1-08002BE10318}
static const GUID kDisplayClass =
    {0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};

int wmain(int argc, wchar_t* argv[]) {
    if (argc < 3) {
        printf("usage: createdevice.exe <inf-path> <hardware-id> [description]\n");
        return 1;
    }
    const wchar_t* infPath = argv[1];
    const wchar_t* hardwareId = argv[2];
    const wchar_t* description = argc > 3 ? argv[3] : L"Virtual Display";

    HDEVINFO devInfo = SetupDiCreateDeviceInfoList(&kDisplayClass, nullptr);
    if (devInfo == INVALID_HANDLE_VALUE) {
        printf("SetupDiCreateDeviceInfoList failed: %lu\n", GetLastError());
        return 1;
    }

    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    if (!SetupDiCreateDeviceInfoW(devInfo, L"DISPLAY", &kDisplayClass, description,
            nullptr, DICD_GENERATE_ID, &data)) {
        printf("SetupDiCreateDeviceInfo failed: %lu\n", GetLastError());
        return 1;
    }

    // Hardware id as a REG_MULTI_SZ: id\0\0
    wchar_t hwid[256];
    wcscpy_s(hwid, hardwareId);
    const size_t len = wcslen(hardwareId);
    hwid[len + 1] = L'\0';
    if (!SetupDiSetDeviceRegistryPropertyW(devInfo, &data, SPDRP_HARDWAREID,
            reinterpret_cast<const BYTE*>(hwid),
            static_cast<DWORD>((len + 2) * sizeof(wchar_t)))) {
        printf("SetDeviceRegistryProperty failed: %lu\n", GetLastError());
        return 1;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfo, &data)) {
        printf("DIF_REGISTERDEVICE failed: %lu\n", GetLastError());
        return 1;
    }
    printf("root device created\n");

    BOOL rebootNeeded = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, hardwareId, infPath,
            INSTALLFLAG_FORCE, &rebootNeeded)) {
        printf("UpdateDriverForPlugAndPlayDevices failed: %lu\n", GetLastError());
        return 1;
    }
    printf("driver bound (reboot needed: %d)\n", rebootNeeded);
    return 0;
}
