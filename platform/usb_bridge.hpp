// Copyright (c) 2026 Jiraiya43
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android Auto over a USB cable: carries the bytes between a phone in accessory mode and one end of a local socket.
// The session sends complete write units over SOCK_SEQPACKET. Incoming packets are arbitrary chunks of a byte stream.
#ifndef ENTRY_AAD_PLATFORM_USB_BRIDGE_HPP
#define ENTRY_AAD_PLATFORM_USB_BRIDGE_HPP

#include <pthread.h>
#include <stdint.h>

#include <atomic>
#include <functional>

#include "usb_accessory.hpp"
#include "usb_device.hpp"

namespace evo {

class UsbBridge {
public:
    enum class End { None, Stop, Session, Detached, Permission, Transfer };
    // Takes both: the phone, its accessory interface claimed, and the bridge's end of the socket pair. When the bridge
    // ends (the phone is unplugged or stops answering, or the session closed its end) the interface is released and
    // both are closed, which the session sees as the phone leaving.
    UsbBridge(UsbDevice* device, const AccessoryEndpoints& endpoints, int socketFd, const std::string& port = "",
              unsigned bus = 0, unsigned address = 0, std::function<bool()> resetOnStop = {});
    ~UsbBridge();  // ends the bridge and joins its thread

    bool start();
    bool finished() const { return finished_; }
    // Once finished.
    End end() const { return end_; }
    bool phoneLeft() const { return end() == End::Detached || end() == End::Permission || end() == End::Transfer; }
    bool phoneGone() const { return end() == End::Detached; }
    uint64_t bytesFromPhone() const { return fromPhone_; }
    uint64_t bytesToPhone() const { return toPhone_; }

private:
    static void* threadMain(void* self);
    void run();
    const char* carry();  // why it ended
    void noteUsbError(int error);

    UsbDevice* device_;
    AccessoryEndpoints endpoints_;
    std::string port_;
    unsigned bus_, address_;
    std::function<bool()> resetOnStop_;
    int socket_;
    int wake_[2];  // written by the destructor: the thread leaves poll()
    pthread_t thread_;
    bool started_;
    std::atomic<bool> stop_, finished_;
    std::atomic<End> end_;
    std::atomic<uint64_t> fromPhone_, toPhone_;
};

}  // namespace evo

#endif
