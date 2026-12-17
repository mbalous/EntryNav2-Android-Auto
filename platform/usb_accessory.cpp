// Copyright (c) 2026 Jiraiya43
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android phones on the USB ports and their switch to accessory mode (see usb_accessory.hpp).
#include "usb_accessory.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace evo {
namespace {

const unsigned kGoogleVendor = 0x18d1;
const unsigned kAccessoryProduct = 0x2d00;     // accessory
const unsigned kAccessoryAdbProduct = 0x2d01;  // accessory and the developer's debugging interface
const unsigned kAppleVendor = 0x05ac;
const unsigned kClassImage = 0x06;  // MTP and PTP
const unsigned kClassHub = 0x09;
const unsigned kClassVendor = 0xff;  // MTP on older phones, debugging, the accessory itself
const unsigned kBulk = 2;

// AOA requests, on endpoint 0 (vendor requests to the device).
const uint8_t kGetProtocol = 51;
const uint8_t kSendString = 52;
const uint8_t kStart = 53;
const unsigned kRequestMs = 500;
// What makes the phone open Android Auto (manufacturer and model), then what it shows about the accessory.
const char* const kIdentity[] = {
    "Android",   "Android Auto", "Android Auto", "2.0.1", "https://github.com/Jiraiya43/EntryNav2-Android-Auto",
    "entry-aad",
};

// A small sysfs attribute as a number; false when missing or not one.
bool readNumber(const std::string& path, int base, unsigned& value) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) {
        return false;
    }
    char text[32] = "";
    const bool got = fgets(text, sizeof(text), f) != nullptr;
    fclose(f);
    if (!got) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const unsigned long n = strtoul(text, &end, base);
    if (errno || end == text || (*end && *end != '\n') || n > 0xffff) {
        return false;
    }
    value = static_cast<unsigned>(n);
    return true;
}

bool isAccessory(unsigned vendor, unsigned product) {
    return vendor == kGoogleVendor &&
           (product == kAccessoryProduct || product == kAccessoryAdbProduct || product == 0x2d04 || product == 0x2d05);
}

// The entries of the folder whose name starts with `prefix`.
std::vector<std::string> entries(const std::string& folder, const std::string& prefix, int* error = nullptr) {
    std::vector<std::string> names;
    DIR* dir = opendir(folder.c_str());
    if (!dir) {
        if (error) {
            *error = errno;
        }
        return names;
    }
    for (;;) {
        errno = 0;
        dirent* entry = readdir(dir);
        if (!entry) {
            if (error) {
                *error = errno;
            }
            break;
        }
        if (!strncmp(entry->d_name, prefix.c_str(), prefix.size())) {
            names.push_back(entry->d_name);
        }
    }
    closedir(dir);
    return names;
}

// The kernel knows the device is soldered in ("fixed"): never a phone.
bool fixedDevice(const std::string& device) {
    FILE* f = fopen((device + "/removable").c_str(), "r");
    if (!f) {
        return false;
    }
    char text[16] = "";
    const bool got = fgets(text, sizeof(text), f) != nullptr;
    fclose(f);
    return got && !strncmp(text, "fixed", 5);
}

bool peripheralClass(unsigned kind) {
    switch (kind) {
        case 1:
        case 3:
        case 7:
        case 8:
        case 9:
        case 0x0e:
        case 0xe0:
            return true;
        default:
            return false;
    }
}

std::string hexClass(int kind) {
    if (kind < 0) {
        return "?";
    }
    char text[16];
    snprintf(text, sizeof(text), "%02x", static_cast<unsigned>(kind));
    return text;
}

}  // namespace

bool validUsbPort(const std::string& port) {
    // digits '-' digits ('.' digits)*
    size_t i = 0;
    const size_t n = port.size();
    if (n > 32) {
        return false;
    }
    for (unsigned part = 0;; ++part) {
        const size_t start = i;
        while (i < n && port[i] >= '0' && port[i] <= '9') {
            ++i;
        }
        if (i == start) {
            return false;
        }
        if (i == n) {
            return part >= 1;
        }
        if (port[i] != (part == 0 ? '-' : '.')) {
            return false;
        }
        ++i;
    }
}

bool readUsbDevice(const char* sysfs, const std::string& port, UsbPhone& out) {
    const std::string device = std::string(sysfs) + "/" + port;
    UsbPhone phone;
    phone.port = port;
    struct stat before, after;
    if (!validUsbPort(port) || stat(device.c_str(), &before) != 0 || !readNumber(device + "/busnum", 10, phone.bus) ||
        !readNumber(device + "/devnum", 10, phone.address) || !readNumber(device + "/idVendor", 16, phone.vendor) ||
        !readNumber(device + "/idProduct", 16, phone.product)) {
        return false;
    }
    phone.accessory = isAccessory(phone.vendor, phone.product);
    if (FILE* f = fopen((device + "/serial").c_str(), "r")) {
        char text[256];
        if (fgets(text, sizeof(text), f)) {
            phone.serial.assign(text, strcspn(text, "\r\n"));
        }
        fclose(f);
    }
    readNumber(device + "/bNumInterfaces", 10, phone.interfaces);
    if (stat(device.c_str(), &after) != 0 || before.st_ino != after.st_ino) {
        return false;
    }
    phone.instance = static_cast<uint64_t>(before.st_ino);
    out = phone;
    return true;
}

int listUsbPhones(const char* sysfs, const std::string& onlyPort, std::vector<UsbPhone>& out,
                  std::vector<std::string>* diagnostics) {
    out.clear();
    if (diagnostics) {
        diagnostics->clear();
    }
    int error = 0;
    std::vector<std::string> names = entries(sysfs, "", &error);
    if (error) {
        return error;
    }
    std::sort(names.begin(), names.end());
    std::vector<UsbPhone> fallback;
    std::vector<size_t> fallbackLines;
    for (const auto& port : names) {
        // Devices only: interfaces have a ':' and root hubs are named "usbN", neither is a valid port name.
        if (!validUsbPort(port)) {
            continue;
        }
        const bool selected = onlyPort.empty() || onlyPort == port;
        if (!selected && !diagnostics) {
            continue;
        }
        const std::string device = std::string(sysfs) + "/" + port;
        UsbPhone phone;
        const bool readable = readUsbDevice(sysfs, port, phone);
        unsigned kind = 0, vendor = phone.vendor, product = phone.product;
        const bool knownClass = readNumber(device + "/bDeviceClass", 16, kind);
        bool peripheral = false, imaging = false, vendorInterface = false;
        std::string classes;
        const std::string prefix = port + ":";
        for (auto it = std::lower_bound(names.begin(), names.end(), prefix);
             it != names.end() && it->compare(0, prefix.size(), prefix) == 0; ++it) {
            unsigned iface = 0;
            const bool known = readNumber(std::string(sysfs) + "/" + *it + "/bInterfaceClass", 16, iface);
            if (known) {
                imaging = imaging || iface == kClassImage;
                vendorInterface = vendorInterface || iface == kClassVendor;
                peripheral = peripheral || peripheralClass(iface);
            }
            if (diagnostics) {
                if (!classes.empty()) {
                    classes += ',';
                }
                classes += hexClass(known ? static_cast<int>(iface) : -1);
            }
        }
        const char* reason = nullptr;
        if (!selected) {
            reason = "skipped: outside configured port";
        } else if (!readable || !knownClass) {
            reason = "skipped: device descriptors unreadable or still enumerating";
        } else if (kind == kClassHub) {
            reason = "skipped: USB hub";
        } else if (phone.vendor == kAppleVendor) {
            reason = "skipped: Apple device";
        } else if (fixedDevice(device)) {
            reason = "skipped: fixed/internal device";
        } else if (phone.vendor == kGoogleVendor && (phone.product == 0x2d02 || phone.product == 0x2d03)) {
            reason = "skipped: audio-only AOA mode";
        } else if (phone.accessory) {
            out.insert(out.begin(), phone);
            AccessoryEndpoints endpoints;
            reason = diagnostics && !readAccessoryEndpoints(sysfs, port, endpoints)
                         ? "candidate: AOA data mode, no unambiguous bulk IN/OUT pair yet"
                         : "candidate: AOA data mode with bulk IN/OUT";
        } else if (peripheralClass(kind)) {
            reason = "skipped: peripheral device class";
        } else if (peripheral) {
            reason = "skipped: peripheral interface class";
        } else if (imaging || vendorInterface) {
            out.push_back(phone);
            reason = imaging ? "candidate: imaging interface" : "candidate: vendor-class interface";
        } else if (kind == 0 || kind == kClassVendor) {
            fallback.push_back(phone);
        } else {
            reason = "skipped: no phone-like interface and no fallback for this device class";
        }
        if (diagnostics) {
            char ids[40] = "VID:PID unknown";
            if (readable ||
                (readNumber(device + "/idVendor", 16, vendor) && readNumber(device + "/idProduct", 16, product))) {
                snprintf(ids, sizeof(ids), "VID:PID %04x:%04x", vendor, product);
            }
            std::string line = port + ": " + ids;
            if (readable) {
                char path[48];
                snprintf(path, sizeof(path), ", bus %u address %u", phone.bus, phone.address);
                line += path;
            }
            line += ", device class " + hexClass(knownClass ? static_cast<int>(kind) : -1);
            line += ", interface classes " + (classes.empty() ? std::string("none") : classes) + "; ";
            if (reason) {
                line += reason;
            } else {
                fallbackLines.push_back(diagnostics->size());
            }
            diagnostics->push_back(line);
        }
    }
    const bool soleFallback = out.empty() && fallback.size() == 1;
    if (diagnostics) {
        const char* reason = soleFallback  ? "candidate: sole fallback without a phone-like interface"
                             : out.empty() ? "skipped: multiple fallback candidates"
                                           : "skipped: a stronger USB candidate is present";
        for (size_t index : fallbackLines) {
            (*diagnostics)[index] += reason;
        }
    }
    if (soleFallback) {
        out.swap(fallback);
    }
    return 0;
}

bool readAccessoryEndpoints(const char* sysfs, const std::string& port, AccessoryEndpoints& out) {
    if (!validUsbPort(port)) {
        return false;
    }
    const std::vector<std::string> interfaces = entries(sysfs, port + ":");
    bool matched = false;
    for (size_t i = 0; i < interfaces.size(); ++i) {
        const std::string interface = std::string(sysfs) + "/" + interfaces[i];
        unsigned kind = 0, subclass = 0;
        if (!readNumber(interface + "/bInterfaceClass", 16, kind) || kind != kClassVendor ||
            !readNumber(interface + "/bInterfaceSubClass", 16, subclass) || subclass != 0xff) {
            continue;
        }
        AccessoryEndpoints found;
        if (!readNumber(interface + "/bInterfaceNumber", 16, found.interface)) {
            continue;
        }
        const std::vector<std::string> names = entries(interface, "ep_");
        for (size_t i = 0; i < names.size(); ++i) {
            const std::string endpoint = interface + "/" + names[i];
            unsigned address = 0, attributes = 0, packet = 0;
            if (!readNumber(endpoint + "/bEndpointAddress", 16, address) ||
                !readNumber(endpoint + "/bmAttributes", 16, attributes) ||
                !readNumber(endpoint + "/wMaxPacketSize", 16, packet) || (attributes & 3) != kBulk || address > 0xff ||
                (address & 0x70) || !(address & 0x0f) || !(packet & 0x7ff)) {
                continue;
            }
            if (address & 0x80) {
                if (found.in) {
                    return false;
                }
                found.in = static_cast<uint8_t>(address);
            } else {
                if (found.out) {
                    return false;
                }
                found.out = static_cast<uint8_t>(address);
                found.outPacket = packet & 0x7ff;
            }
        }
        if (!found.in || !found.out || !found.outPacket) {
            continue;
        }
        if (matched) {
            return false;
        }
        matched = true;
        out = found;
    }
    return matched;
}

int readUsbSetting(const char* path, std::string& port) {
    port.clear();
    FILE* f = fopen(path, "r");
    if (!f) {
        return errno == ENOENT ? 0 : -1;
    }
    char text[64] = "";
    const size_t n = fread(text, 1, sizeof(text) - 1, f);
    const bool whole = feof(f) != 0;
    fclose(f);
    std::string value(text, n);
    while (!value.empty() &&
           (value[value.size() - 1] == '\n' || value[value.size() - 1] == '\r' || value[value.size() - 1] == ' ')) {
        value.erase(value.size() - 1);
    }
    if (!whole || (!value.empty() && !validUsbPort(value))) {
        return -1;
    }
    port = value;
    return 1;
}

AccessorySwitch askAccessoryMode(UsbDevice& device, unsigned& protocol, int& probeResult, int* actionResult,
                                 bool (*cancelled)(void*), void* context) {
    uint8_t version[2] = {0, 0};
    const int n = cancelled && cancelled(context)
                      ? -ECANCELED
                      : device.control(0xc0, kGetProtocol, 0, 0, version, sizeof(version), kRequestMs);
    probeResult = n;
    protocol = version[0] | (static_cast<unsigned>(version[1]) << 8);
    if (n == -ETIMEDOUT || (n >= 0 && n < static_cast<int>(sizeof(version)))) {
        return kSwitchProbeFailed;
    }
    if (n != static_cast<int>(sizeof(version)) || protocol < 1) {
        return kSwitchNotAndroid;
    }
    for (unsigned i = 0; i < sizeof(kIdentity) / sizeof(kIdentity[0]); ++i) {
        // The string with its ending zero, as the protocol asks.
        std::vector<uint8_t> text(kIdentity[i], kIdentity[i] + strlen(kIdentity[i]) + 1);
        const int sent = cancelled && cancelled(context)
                             ? -ECANCELED
                             : device.control(0x40, kSendString, 0, static_cast<uint16_t>(i), &text[0],
                                              static_cast<uint16_t>(text.size()), kRequestMs);
        if (sent != static_cast<int>(text.size())) {
            if (actionResult) {
                *actionResult = sent;
            }
            return kSwitchFailed;
        }
    }
    if (cancelled && cancelled(context)) {
        return kSwitchFailed;
    }
    // The phone may leave the bus before it acknowledges: only its return as an accessory tells that it worked.
    const int started = device.control(0x40, kStart, 0, 0, nullptr, 0, kRequestMs);
    if (actionResult) {
        *actionResult = started;
    }
    return kSwitchAsked;
}

}  // namespace evo
