#include "UsbDevice.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <usbiodef.h>
#include <winusb.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "cfgmgr32.lib")

namespace lm::usb {

std::string usbErrorText(unsigned long code)
{
    char *msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   code, 0, reinterpret_cast<char *>(&msg), 0, nullptr);
    std::string s = msg ? msg : "unknown error";
    if (msg)
        LocalFree(msg);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == '.'))
        s.pop_back();
    return s + " (" + std::to_string(code) + ")";
}

namespace {
// \\?\usb#vid_1711&pid_30e0#<instance>#{guid}. The instance ID is the
// device's USB serial number when it has a usable one; otherwise Windows makes
// one up from the port ("6&1a2b3c4d&0&2"), which is no serial at all and is
// not reported as one. The camera's own serial is read once it is open
// (Dmc6200Camera::open), identically on every platform.
std::string serialFromPath(const std::string &path)
{
    const auto a = path.find('#');
    if (a == std::string::npos)
        return {};
    const auto b = path.find('#', a + 1);
    const auto c = b == std::string::npos ? std::string::npos : path.find('#', b + 1);
    if (b == std::string::npos || c == std::string::npos)
        return {};
    const std::string instance = path.substr(b + 1, c - b - 1);
    return instance.find('&') == std::string::npos ? instance : std::string();
}
} // namespace

std::vector<DeviceId> Device::find(uint16_t vid, uint16_t pid)
{
    std::vector<DeviceId> out;
    char needle[32];
    std::snprintf(needle, sizeof(needle), "vid_%04x&pid_%04x", vid, pid);
    // Every USB device exposes GUID_DEVINTERFACE_USB_DEVICE; opening it with
    // WinUsb_Initialize only succeeds when WinUSB is the function driver.
    ULONG len = 0;
    GUID guid = GUID_DEVINTERFACE_USB_DEVICE;
    if (CM_Get_Device_Interface_List_SizeA(&len, &guid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS
        || len == 0)
        return out;
    std::vector<char> buf(len);
    if (CM_Get_Device_Interface_ListA(&guid, nullptr, buf.data(), len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return out;
    for (const char *p = buf.data(); *p; p += std::strlen(p) + 1) {
        std::string s(p), lower(p);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (lower.find(needle) != std::string::npos)
            out.push_back({s, serialFromPath(s)});
    }
    return out;
}

bool Device::needsDriverInstall()
{
    return true;
}

std::string Device::backendDescription()
{
    return "WinUSB";
}

bool Device::resetDevice()
{
    // WinUsb_ResetPipe on every pipe is the closest WinUSB equivalent: WinUSB
    // has no port reset. A real re-enumeration needs the UCSI power cycle
    // (camera/usb/UsbCPower.h) or unplugging the cable.
    bool ok = true;
    for (const auto &e : m_endpoints)
        ok = resetPipe(e.address) && ok;
    return ok;
}

std::unique_ptr<Device> Device::open(const std::string &path, std::string &error)
{
    std::unique_ptr<Device> d(new Device());
    d->m_path = path;
    HANDLE f = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        error = "Cannot open device: " + usbErrorText(GetLastError());
        return nullptr;
    }
    d->m_file = f;
    WINUSB_INTERFACE_HANDLE h = nullptr;
    if (!WinUsb_Initialize(f, &h)) {
        DWORD e = GetLastError();
        error = "WinUSB is not bound to this device (" + usbErrorText(e)
                + "). Install driver/LeicaUsb3Cam.inf with driver/install_driver.ps1.";
        return nullptr;
    }
    d->m_winusb = h;

    USB_DEVICE_DESCRIPTOR dd{};
    ULONG got = 0;
    if (WinUsb_GetDescriptor(h, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, reinterpret_cast<PUCHAR>(&dd), sizeof(dd), &got)) {
        d->m_desc.vid = dd.idVendor;
        d->m_desc.pid = dd.idProduct;
        d->m_desc.bcdUSB = dd.bcdUSB;
        d->m_desc.bcdDevice = dd.bcdDevice;
        if (dd.iManufacturer)
            d->m_desc.manufacturer = d->getString(dd.iManufacturer);
        if (dd.iProduct)
            d->m_desc.product = d->getString(dd.iProduct);
        if (dd.iSerialNumber)
            d->m_desc.serial = d->getString(dd.iSerialNumber);
    }
    UCHAR speed = 0;
    ULONG slen = sizeof(speed);
    if (WinUsb_QueryDeviceInformation(h, DEVICE_SPEED, &slen, &speed))
        d->m_desc.speed = speed;
    USB_INTERFACE_DESCRIPTOR id{};
    if (WinUsb_QueryInterfaceSettings(h, 0, &id)) {
        for (UCHAR i = 0; i < id.bNumEndpoints; ++i) {
            WINUSB_PIPE_INFORMATION pi{};
            if (WinUsb_QueryPipe(h, 0, i, &pi))
                d->m_endpoints.push_back({pi.PipeId, uint8_t(pi.PipeType), pi.MaximumPacketSize});
        }
    }
    return d;
}

Device::~Device()
{
    if (m_winusb)
        WinUsb_Free(m_winusb);
    if (m_file)
        CloseHandle(m_file);
}

thread_local unsigned long Device::m_lastError = 0; // per thread, see UsbDevice.h

std::string Device::lastErrorText() const
{
    return usbErrorText(m_lastError);
}

int Device::control(uint8_t requestType, uint8_t request, uint16_t value, uint16_t index, void *data,
                          uint16_t length, unsigned timeoutMs)
{
    WINUSB_SETUP_PACKET sp{};
    sp.RequestType = requestType;
    sp.Request = request;
    sp.Value = value;
    sp.Index = index;
    sp.Length = length;
    ULONG tmo = timeoutMs;
    WinUsb_SetPipePolicy(m_winusb, 0, PIPE_TRANSFER_TIMEOUT, sizeof(tmo), &tmo);
    ULONG done = 0;
    if (!WinUsb_ControlTransfer(m_winusb, sp, static_cast<PUCHAR>(data), length, &done, nullptr)) {
        m_lastError = GetLastError();
        return -1;
    }
    return int(done);
}

namespace {
// Owns a manual-reset Win32 event (h is null if creation failed).
struct EventHandle {
    HANDLE h = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    EventHandle() = default;
    EventHandle(const EventHandle &) = delete;
    EventHandle &operator=(const EventHandle &) = delete;
    ~EventHandle()
    {
        if (h)
            CloseHandle(h);
    }
};

long long syncTransfer(void *h, uint8_t ep, void *data, size_t len, unsigned timeoutMs, bool isRead,
                       unsigned long &lastError)
{
    EventHandle event;
    if (!event.h) {
        lastError = GetLastError();
        return -1;
    }
    OVERLAPPED ov{};
    ov.hEvent = event.h;
    ULONG done = 0;
    BOOL ok = isRead ? WinUsb_ReadPipe(h, ep, static_cast<PUCHAR>(data), ULONG(len), &done, &ov)
                     : WinUsb_WritePipe(h, ep, static_cast<PUCHAR>(const_cast<void *>(data)), ULONG(len), &done, &ov);
    if (!ok && GetLastError() != ERROR_IO_PENDING) {
        lastError = GetLastError();
        return -1;
    }
    if (WaitForSingleObject(ov.hEvent, timeoutMs) != WAIT_OBJECT_0) {
        WinUsb_AbortPipe(h, ep);
        // wait for the abort to complete the request (the buffer is in use until then)
        done = 0;
        WinUsb_GetOverlappedResult(h, &ov, &done, TRUE);
        // As in the libusb backend: data that arrived before the timeout (or the
        // whole transfer, if it completed just as the wait expired) is a
        // successful short transfer, not an error that loses it.
        if (done > 0)
            return done;
        lastError = ERROR_SEM_TIMEOUT;
        return -1;
    }
    if (!WinUsb_GetOverlappedResult(h, &ov, &done, FALSE)) {
        lastError = GetLastError();
        return -1;
    }
    return done;
}
} // namespace

int Device::write(uint8_t ep, const void *data, size_t len, unsigned timeoutMs)
{
    return int(syncTransfer(m_winusb, ep, const_cast<void *>(data), len, timeoutMs, false, m_lastError));
}

int Device::read(uint8_t ep, void *data, size_t len, unsigned timeoutMs)
{
    return int(syncTransfer(m_winusb, ep, data, len, timeoutMs, true, m_lastError));
}

bool Device::setPipeTimeout(uint8_t ep, unsigned timeoutMs)
{
    ULONG v = timeoutMs;
    return WinUsb_SetPipePolicy(m_winusb, ep, PIPE_TRANSFER_TIMEOUT, sizeof(v), &v);
}

bool Device::setRawIo(uint8_t ep, bool on)
{
    UCHAR v = on;
    return WinUsb_SetPipePolicy(m_winusb, ep, RAW_IO, sizeof(v), &v);
}

bool Device::setAutoClearStall(uint8_t ep, bool on)
{
    UCHAR v = on;
    return WinUsb_SetPipePolicy(m_winusb, ep, AUTO_CLEAR_STALL, sizeof(v), &v);
}

bool Device::resetPipe(uint8_t ep) { return WinUsb_ResetPipe(m_winusb, ep); }
bool Device::abortPipe(uint8_t ep) { return WinUsb_AbortPipe(m_winusb, ep); }
bool Device::flushPipe(uint8_t ep) { return WinUsb_FlushPipe(m_winusb, ep); }

uint32_t Device::maxTransferSize(uint8_t ep) const
{
    ULONG v = 0, len = sizeof(v);
    WinUsb_GetPipePolicy(m_winusb, ep, MAXIMUM_TRANSFER_SIZE, &len, &v);
    return v;
}

bool Device::selectAltSetting(uint8_t alt)
{
    if (!WinUsb_SetCurrentAlternateSetting(m_winusb, alt)) {
        m_lastError = GetLastError();
        return false;
    }
    m_endpoints.clear();
    USB_INTERFACE_DESCRIPTOR id{};
    if (WinUsb_QueryInterfaceSettings(m_winusb, alt, &id)) {
        for (UCHAR i = 0; i < id.bNumEndpoints; ++i) {
            WINUSB_PIPE_INFORMATION pi{};
            if (WinUsb_QueryPipe(m_winusb, alt, i, &pi))
                m_endpoints.push_back({pi.PipeId, uint8_t(pi.PipeType), pi.MaximumPacketSize});
        }
    }
    return true;
}

std::vector<uint8_t> Device::getDescriptor(uint8_t type, uint8_t index, uint16_t lang, uint16_t length)
{
    std::vector<uint8_t> buf(length);
    ULONG got = 0;
    if (!WinUsb_GetDescriptor(m_winusb, type, index, lang, buf.data(), length, &got)) {
        m_lastError = GetLastError();
        return {};
    }
    buf.resize(got);
    return buf;
}

std::string Device::getString(uint8_t index, uint16_t lang)
{
    auto d = getDescriptor(USB_STRING_DESCRIPTOR_TYPE, index, lang, 255);
    if (d.size() < 2)
        return {};
    std::wstring w;
    for (size_t i = 2; i + 1 < d.size() && i < d[0]; i += 2)
        w.push_back(wchar_t(d[i] | (d[i + 1] << 8)));
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

} // namespace lm::usb
