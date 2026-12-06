// Copyright (c) 2026 Jiraiya43
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Finding an Android phone on the car's USB ports and asking it to become an Android Open Accessory (AOA), the mode
// Android Auto speaks over a cable. Written from the public AOA protocol (source.android.com/docs/core/interaction/
// accessories/aoa). Sysfs descriptors narrow the candidates before any control request is sent.
#ifndef ENTRY_AAD_PLATFORM_USB_ACCESSORY_HPP
#define ENTRY_AAD_PLATFORM_USB_ACCESSORY_HPP

#include <stdint.h>

#include <string>
#include <vector>

#include "usb_device.hpp"

namespace evo {

// A device that may be a phone, or is one in accessory mode.
struct UsbPhone {
    std::string port;  // its place on the bus as the kernel names it: "1-1", "3-1.2"
    std::string serial;
    uint64_t instance;  // sysfs directory inode, not a physical identifier
    unsigned bus, address, vendor, product, interfaces;
    bool accessory;
    UsbPhone() : instance(0), bus(0), address(0), vendor(0), product(0), interfaces(0), accessory(false) {}
};

// The two bulk endpoints of one accessory interface.
struct AccessoryEndpoints {
    uint8_t in, out;
    unsigned interface;
    unsigned outPacket;  // the largest packet out: a transfer of a multiple of it needs an empty one after it
    AccessoryEndpoints() : in(0), out(0), interface(0), outPacket(0) {}
};

// A port name as the kernel writes it: bus, dash, port, then ".port" per hub. Nothing else, so it can go in a path.
bool validUsbPort(const std::string& port);

// Returns zero for a successful scan (including an empty bus), or the scan's errno.
// Optional diagnostics describe every physical port entry, including ones outside the configured port.
int listUsbPhones(const char* sysfs, const std::string& onlyPort, std::vector<UsbPhone>& out,
                  std::vector<std::string>* diagnostics = nullptr);
// The device at that port right now, whatever it is; false when there is none or it cannot be read.
bool readUsbDevice(const char* sysfs, const std::string& port, UsbPhone& out);
// False until the kernel exposes a non-ADB accessory interface with both bulk endpoints.
bool readAccessoryEndpoints(const char* sysfs, const std::string& port, AccessoryEndpoints& out);

// The USB setting file (service_contract.hpp, kUsb): 0 when there is none (wireless), 1 when Android Auto goes over
// USB, with `port` empty for every port or holding the one named in the file, -1 when the file holds anything else.
int readUsbSetting(const char* path, std::string& port);

enum AccessorySwitch {
    kSwitchAsked,        // START issued; only re-enumeration proves the switch
    kSwitchNotAndroid,   // the AOA version request was rejected or returned an unsupported protocol
    kSwitchProbeFailed,  // the version request failed temporarily or returned an incomplete response
    kSwitchFailed,       // it answered, then a request failed
};
// probeResult is the byte count or negative errno from the AOA version request.
AccessorySwitch askAccessoryMode(UsbDevice& device, unsigned& protocol, int& probeResult, int* actionResult = nullptr,
                                 bool (*cancelled)(void*) = nullptr, void* context = nullptr);

}  // namespace evo

#endif
