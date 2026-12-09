// Copyright (c) 2026 Jiraiya43
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The USB half of a wired start: watches the USB ports for an Android phone, switches it to accessory mode and hands
// the service a socket to it, one phone at a time. The wired counterpart of wireless_loop.
#ifndef ENTRY_AAD_PLATFORM_USB_LOOP_HPP
#define ENTRY_AAD_PLATFORM_USB_LOOP_HPP

#include <string>

#include "usb_device.hpp"

namespace evo {

// What the loop asks of the service, from the loop's own thread.
class UsbHost {
public:
    enum class End { Unreported, Idle, Stale, Stop, Lower12, Lower16 };
    virtual bool stopRequested() = 0;
    virtual uint32_t nowMs();
    // A phone connection is being prepared or its Android Auto session runs: no new phone meanwhile.
    virtual bool projectionBusy() = 0;
    // Transport opened, not projection ready. The host owns the sequenced-packet socket.
    virtual void usbPhoneReady(int fd, unsigned openingMinor) = 0;
    virtual bool usbSessionReachedDiscovery() = 0;
    virtual End usbSessionEnd() { return End::Unreported; }

protected:
    ~UsbHost() {}
};

struct UsbLoopSetup {
    std::string port;                                    // empty: every port; else the only one looked at
    const char* sysfs;                                   // where the kernel lists the devices
    UsbDevice* (*open)(unsigned bus, unsigned address);  // openUsbDevice; the tests have their own
    unsigned turnMs;                                     // between two looks at the bus
    unsigned returnMs;                                   // observation deadline after START or reset
    UsbLoopSetup() : sysfs("/sys/bus/usb/devices"), open(openUsbDevice), turnMs(500), returnMs(5000) {}
};

// One owner from discovery to transport teardown. Stop never resets the device.
void runUsbLoop(const UsbLoopSetup& setup, UsbHost& host);

}  // namespace evo

#endif
