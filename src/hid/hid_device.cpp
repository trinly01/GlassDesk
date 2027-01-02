#include "hid/hid_device.h"

#include <stdexcept>
#include <system_error>

#include <windows.h>
#include <hidsdi.h>

namespace glassdesk {
namespace {

[[noreturn]] void throwLastError(const char* operation) {
    throw std::system_error(
        static_cast<int>(GetLastError()),
        std::system_category(),
        operation);
}

HANDLE asHandle(void* value) {
    return static_cast<HANDLE>(value);
}

void cancelAndRetireIo(HANDLE handle, OVERLAPPED& overlapped) {
    CancelIoEx(handle, &overlapped);
    DWORD ignoredBytes = 0;
    // Always wait until the kernel has retired the operation before the stack
    // OVERLAPPED or caller buffer can go out of scope. The result is expected to
    // be ERROR_OPERATION_ABORTED and is intentionally not propagated.
    (void)GetOverlappedResult(handle, &overlapped, &ignoredBytes, TRUE);
}

} // namespace

HidDevice::HidDevice(HidDevice&& other) noexcept
    : handle_(other.handle_), event_(other.event_), readOnly_(other.readOnly_) {
    other.handle_ = nullptr;
    other.event_ = nullptr;
    other.readOnly_ = false;
}

HidDevice& HidDevice::operator=(HidDevice&& other) noexcept {
    if (this != &other) {
        close();
        handle_ = other.handle_;
        event_ = other.event_;
        readOnly_ = other.readOnly_;
        other.handle_ = nullptr;
        other.event_ = nullptr;
        other.readOnly_ = false;
    }
    return *this;
}

HidDevice::~HidDevice() {
    close();
}

HidDevice HidDevice::open(const std::wstring& path) {
    HidDevice result;
    HANDLE handle = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        // Some driver stacks refuse write access even when streaming reads
        // would work fine. Fall back to read-only rather than losing the
        // device entirely; command writes will simply fail later.
        if (GetLastError() != ERROR_ACCESS_DENIED) {
            throwLastError("CreateFileW(HID)");
        }
        handle = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            throwLastError("CreateFileW(HID)");
        }
        result.readOnly_ = true;
    }

    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        const DWORD error = GetLastError();
        CloseHandle(handle);
        throw std::system_error(
            static_cast<int>(error), std::system_category(), "CreateEventW(HID)");
    }

    result.handle_ = handle;
    result.event_ = event;
    // The hidclass driver's per-handle report ring defaults to ~32 reports;
    // at a 1 kHz stream a scheduler stall past ~32 ms silently drops
    // reports - lost rotation the fusion layer cannot recover. 512 entries
    // costs ~32 KB of nonpaged pool and buys half a second of stall budget.
    HidD_SetNumInputBuffers(asHandle(handle), 512);
    return result;
}

void HidDevice::writeReport(std::span<const uint8_t> report, uint32_t timeoutMs) {
    if (readOnly_) {
        throw std::system_error(
            static_cast<int>(ERROR_ACCESS_DENIED), std::system_category(),
            "WriteFile(HID): device opened read-only");
    }
    if (report.empty() || report.size() > MAXDWORD) {
        throw std::invalid_argument("invalid HID report size");
    }

    ResetEvent(asHandle(event_));
    OVERLAPPED overlapped{};
    overlapped.hEvent = asHandle(event_);
    DWORD bytesWritten = 0;
    const BOOL immediate = WriteFile(
        asHandle(handle_),
        report.data(),
        static_cast<DWORD>(report.size()),
        &bytesWritten,
        &overlapped);
    if (immediate) {
        return;
    }

    const DWORD writeError = GetLastError();
    if (writeError != ERROR_IO_PENDING) {
        throw std::system_error(
            static_cast<int>(writeError), std::system_category(), "WriteFile(HID)");
    }

    const DWORD waitResult = WaitForSingleObject(asHandle(event_), timeoutMs);
    if (waitResult != WAIT_OBJECT_0) {
        cancelAndRetireIo(asHandle(handle_), overlapped);
        if (waitResult == WAIT_TIMEOUT) {
            throw std::system_error(
                static_cast<int>(ERROR_TIMEOUT), std::system_category(), "HID write timeout");
        }
        throwLastError("WaitForSingleObject(HID write)");
    }

    if (!GetOverlappedResult(asHandle(handle_), &overlapped, &bytesWritten, FALSE)) {
        throwLastError("GetOverlappedResult(HID write)");
    }
}

bool HidDevice::readReport(
    std::span<uint8_t> buffer,
    size_t& bytesRead,
    uint32_t timeoutMs) {
    if (buffer.empty() || buffer.size() > MAXDWORD) {
        throw std::invalid_argument("invalid HID input buffer size");
    }

    bytesRead = 0;
    ResetEvent(asHandle(event_));
    OVERLAPPED overlapped{};
    overlapped.hEvent = asHandle(event_);
    DWORD bytesTransferred = 0;
    const BOOL immediate = ReadFile(
        asHandle(handle_),
        buffer.data(),
        static_cast<DWORD>(buffer.size()),
        &bytesTransferred,
        &overlapped);
    if (immediate) {
        bytesRead = bytesTransferred;
        return bytesRead != 0;
    }

    const DWORD readError = GetLastError();
    if (readError != ERROR_IO_PENDING) {
        throw std::system_error(
            static_cast<int>(readError), std::system_category(), "ReadFile(HID)");
    }

    const DWORD waitResult = WaitForSingleObject(asHandle(event_), timeoutMs);
    if (waitResult == WAIT_TIMEOUT) {
        // The read can complete between the wait timing out and the cancel:
        // throwing those bytes away is lost rotation at 1 kHz, so consume a
        // winner instead of discarding it.
        if (GetOverlappedResult(asHandle(handle_), &overlapped, &bytesTransferred, FALSE)) {
            bytesRead = bytesTransferred;
            return bytesRead != 0;
        }
        cancelAndRetireIo(asHandle(handle_), overlapped);
        return false;
    }
    if (waitResult != WAIT_OBJECT_0) {
        cancelAndRetireIo(asHandle(handle_), overlapped);
        throwLastError("WaitForSingleObject(HID read)");
    }

    if (!GetOverlappedResult(asHandle(handle_), &overlapped, &bytesTransferred, FALSE)) {
        const DWORD overlappedError = GetLastError();
        if (overlappedError == ERROR_OPERATION_ABORTED) {
            return false;
        }
        throw std::system_error(
            static_cast<int>(overlappedError),
            std::system_category(),
            "GetOverlappedResult(HID read)");
    }

    bytesRead = bytesTransferred;
    return bytesRead != 0;
}

void HidDevice::close() noexcept {
    if (handle_ != nullptr) {
        CloseHandle(asHandle(handle_));
        handle_ = nullptr;
    }
    if (event_ != nullptr) {
        CloseHandle(asHandle(event_));
        event_ = nullptr;
    }
}

} // namespace glassdesk
