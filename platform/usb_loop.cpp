// Copyright (c) 2026 Jiraiya43
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "usb_loop.hpp"

#include <linux/netlink.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <memory>

#include "evo_log.hpp"
#include "usb_accessory.hpp"
#include "usb_bridge.hpp"

namespace evo {

uint32_t UsbHost::nowMs() {
    return monoMs();
}

namespace {

const uint32_t kBusyRetryMs = 2000;
const unsigned kMaxAoaRetries = 3;

int watchUsb(const char* sysfs) {
    if (strcmp(sysfs, "/sys/bus/usb/devices") != 0) {
        return -1;
    }
    const int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) {
        return -1;
    }
    sockaddr_nl address;
    memset(&address, 0, sizeof(address));
    address.nl_family = AF_NETLINK;
    address.nl_groups = 1;
    if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool samePort(const UsbPhone& a, const UsbPhone& b) {
    return a.port == b.port && a.bus == b.bus;
}

bool compatibleSerial(const UsbPhone& a, const UsbPhone& b) {
    return a.serial.empty() || b.serial.empty() || a.serial == b.serial;
}

bool sameEnumeration(const UsbPhone& a, const UsbPhone& b) {
    return samePort(a, b) && compatibleSerial(a, b) && a.address == b.address && a.vendor == b.vendor &&
           a.product == b.product && a.instance == b.instance;
}

bool denied(int why) {
    return why == EACCES || why == EPERM || why == EBUSY;
}

class Loop {
public:
    Loop(const UsbLoopSetup& setup, UsbHost& host) : setup_(setup), host_(host) {}

    void run() {
        watch_ = watchUsb(setup_.sysfs);
        ELOG("UsbLoop", "watching USB (%s)", watch_ >= 0 ? "hotplug with reconciliation" : "polling");
        while (!host_.stopRequested()) {
            const unsigned wait = turn();
            if (wait) {
                rest(wait);
            }
        }
        bridge_.reset();
        if (watch_ >= 0) {
            close(watch_);
        }
    }

private:
    enum class Transition { None, Switch, Reset };

    void rest(unsigned ms) {
        for (unsigned waited = 0; waited < ms && !host_.stopRequested(); waited += 20) {
            if (watch_ < 0) {
                usleep(20000);
                continue;
            }
            pollfd p = {watch_, POLLIN, 0};
            if (poll(&p, 1, 20) <= 0) {
                continue;
            }
            char event[4096];
            const ssize_t len = recv(watch_, event, sizeof(event), MSG_DONTWAIT | MSG_TRUNC);
            if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(watch_);
                watch_ = -1;
                return;
            }
            if (len < 0 || static_cast<size_t>(len) >= sizeof(event)) {
                return;
            }
            for (ssize_t i = 0; i + 14 <= len; ++i) {
                if ((i == 0 || event[i - 1] == '\0') && memcmp(event + i, "SUBSYSTEM=usb", 14) == 0) {
                    return;
                }
            }
        }
    }

    void park(const UsbPhone& phone, const char* reason) {
        ELOG("UsbLoop", "%s: %s; waiting for a different enumeration", phone.port.c_str(), reason);
        parked_[phone.port] = phone;
    }

    void begin(const UsbPhone& phone) {
        target_ = phone;
        failures_ = sessions_ = 0;
        openingMinor_ = 0;
        reswitched_ = reset_ = stale_ = waitingForClaim_ = false;
        episodeSince_ = host_.nowMs();
    }

    unsigned turn() {
        if (bridge_) {
            if (bridge_->finished() && !host_.projectionBusy()) {
                bridgeEnded();
            }
            return setup_.turnMs;
        }
        if (host_.projectionBusy()) {
            return setup_.turnMs;
        }
        if (transition_ != Transition::None) {
            return observe();
        }
        std::vector<UsbPhone> phones;
        std::vector<std::string> diagnostics;
        const int scanError = listUsbPhones(setup_.sysfs, setup_.port, phones, &diagnostics);
        logScan(scanError, phones.size(), diagnostics);
        if (scanError) {
            return setup_.turnMs;
        }
        for (auto it = parked_.begin(); it != parked_.end();) {
            UsbPhone now;
            if (!readUsbDevice(setup_.sysfs, it->first, now) || !sameEnumeration(now, it->second)) {
                parked_.erase(it++);
            } else {
                ++it;
            }
        }
        const UsbPhone* chosen = nullptr;
        for (const auto& phone : phones) {
            if (parked_.count(phone.port)) {
                continue;
            }
            if (chosen) {
                if (!ambiguous_) {
                    ELOG("UsbLoop", "multiple candidates; waiting for unambiguous selection");
                }
                ambiguous_ = true;
                return idleDelay();
            }
            chosen = &phone;
        }
        ambiguous_ = false;
        if (!chosen) {
            target_ = UsbPhone();
            return idleDelay();
        }
        if (!sameEnumeration(target_, *chosen)) {
            begin(*chosen);
        }
        if (chosen->accessory) {
            useAccessory(*chosen, phones.size() == 1);
        } else {
            askPhone(*chosen, false);
        }
        return transition_ == Transition::None ? setup_.turnMs : 0;
    }

    unsigned idleDelay() const { return watch_ >= 0 ? 5000 : setup_.turnMs; }

    void logScan(int error, size_t candidates, std::vector<std::string>& diagnostics) {
        if (error) {
            if (error != lastScanError_) {
                ELOG("UsbLoop", "USB sysfs scan unreadable: errno %d", error);
            }
            lastScanError_ = error;
            return;
        }
        if (haveSnapshot_ && !lastScanError_ && diagnostics == lastSnapshot_) {
            return;
        }
        const char* phase = lastScanError_ ? "recovered" : haveSnapshot_ ? "changed" : "initial";
        const char* scope = setup_.port.empty() ? "all ports" : setup_.port.c_str();
        if (diagnostics.empty()) {
            ELOG("UsbLoop", "%s USB snapshot (%s): no port devices enumerated", phase, scope);
        } else {
            ELOG("UsbLoop", "%s USB snapshot (%s): %zu port devices, %zu descriptor candidates", phase, scope,
                 diagnostics.size(), candidates);
            for (const auto& line : diagnostics) {
                ELOG("UsbLoop", "  %s", line.c_str());
            }
        }
        haveSnapshot_ = true;
        lastScanError_ = 0;
        lastSnapshot_.swap(diagnostics);
    }

    std::unique_ptr<UsbDevice> openCurrent(const UsbPhone& phone) {
        UsbPhone now;
        if (host_.stopRequested() || !readUsbDevice(setup_.sysfs, phone.port, now) || !sameEnumeration(now, phone)) {
            errno = ENODEV;
            return std::unique_ptr<UsbDevice>();
        }
        std::unique_ptr<UsbDevice> device(setup_.open(phone.bus, phone.address));
        if (device && (!readUsbDevice(setup_.sysfs, phone.port, now) || !sameEnumeration(now, phone))) {
            device.reset();
            errno = ENODEV;
        }
        return device;
    }

    void openFailed(const UsbPhone& phone, int why) {
        ELOG("UsbLoop", "open/claim on %s failed: errno %d", phone.port.c_str(), why);
        if (why == EBUSY) {
            waitingForClaim_ = true;
            claimBusySince_ = host_.nowMs();
        } else if (why == EACCES || why == EPERM || ++failures_ >= 4) {
            park(phone, "USB open/claim not available");
        }
    }

    void bridgeEnded() {
        const auto end = host_.usbSessionEnd();
        const auto link = bridge_->end();
        const bool gone = link == UsbBridge::End::Detached;
        const uint32_t elapsed = host_.nowMs() - bridgeSince_;
        ELOG("UsbLoop", "session ended after %u ms (GAL cause %d, transport cause %d)", elapsed, static_cast<int>(end),
             static_cast<int>(link));
        if (host_.usbSessionReachedDiscovery()) {
            failures_ = sessions_ = 0;
            reswitched_ = reset_ = false;
        }
        bridge_.reset();
        if (gone || link == UsbBridge::End::Permission || end == UsbHost::End::Stop) {
            park(target_, gone                                 ? "USB detached"
                          : link == UsbBridge::End::Permission ? "USB permission lost"
                                                               : "session stopped");
            target_ = UsbPhone();
        } else if ((end == UsbHost::End::Lower12 || end == UsbHost::End::Lower16) && !openingMinor_ && sessions_ == 1) {
            openingMinor_ = end == UsbHost::End::Lower16 ? 6 : 2;
            ELOG("UsbLoop", "reopening the same accessory to negotiate GAL 1.%u", openingMinor_);
        } else {
            stale_ = end == UsbHost::End::Stale;
        }
    }

    void useAccessory(const UsbPhone& phone, bool sole) {
        if (sessions_ >= 2) {
            if (!stale_ || !sole) {
                park(phone, "reopen exhausted; no safe disruptive recovery");
            } else if (!reswitched_) {
                reswitched_ = true;
                askPhone(phone, true);
            } else if (!reset_ && phone.product == 0x2d00 && phone.interfaces == 1 && !phone.serial.empty()) {
                resetPhone(phone);
            } else {
                park(phone, "recovery exhausted or device reset unsafe");
            }
            return;
        }
        if (waitingForClaim_ && host_.nowMs() - claimBusySince_ < kBusyRetryMs) {
            return;
        }
        waitingForClaim_ = false;
        AccessoryEndpoints endpoints;
        if (!readAccessoryEndpoints(setup_.sysfs, phone.port, endpoints)) {
            return;
        }
        auto device = openCurrent(phone);
        if (!device || !device->claimInterface(endpoints.interface)) {
            openFailed(phone, errno);
            return;
        }
        int fds[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0) {
            const int why = errno;
            device->releaseInterface(endpoints.interface);
            openFailed(phone, why);
            return;
        }
        auto resetOnStop = [this, phone]() {
            UsbPhone now;
            return host_.stopRequested() && phone.product == 0x2d00 && phone.interfaces == 1 && !phone.serial.empty() &&
                   readUsbDevice(setup_.sysfs, phone.port, now) && sameEnumeration(phone, now) && now.interfaces == 1 &&
                   now.serial == phone.serial;
        };
        bridge_.reset(
            new UsbBridge(device.release(), endpoints, fds[0], phone.port, phone.bus, phone.address, resetOnStop));
        if (!bridge_->start()) {
            bridge_.reset();
            close(fds[1]);
            openFailed(phone, EAGAIN);
            return;
        }
        ++sessions_;
        failures_ = 0;
        bridgeSince_ = host_.nowMs();
        ELOG("UsbLoop", "USB opened on %s after %u ms (session attempt %u); starting GAL", phone.port.c_str(),
             bridgeSince_ - episodeSince_, sessions_);
        host_.usbPhoneReady(fds[1], openingMinor_);
    }

    void resetPhone(const UsbPhone& phone) {
        UsbPhone now;
        AccessoryEndpoints endpoints;
        auto device = openCurrent(phone);
        if (!device || !readAccessoryEndpoints(setup_.sysfs, phone.port, endpoints) ||
            !device->claimInterface(endpoints.interface) || !readUsbDevice(setup_.sysfs, phone.port, now) ||
            !sameEnumeration(phone, now) || now.serial != phone.serial || now.interfaces != 1) {
            park(phone, "cannot establish exclusive accessory ownership for reset");
            return;
        }
        if (host_.stopRequested()) {
            return;
        }
        reset_ = true;
        resetSucceeded_ = device->reset();
        const int error = resetSucceeded_ ? 0 : errno;
        ELOG("UsbLoop", "targeted USB reset on %s returned errno %d; observing bus", phone.port.c_str(), error);
        transition_ = Transition::Reset;
        transitionSince_ = host_.nowMs();
    }

    void askPhone(const UsbPhone& phone, bool recovery) {
        auto device = openCurrent(phone);
        if (!device) {
            openFailed(phone, errno);
            return;
        }
        AccessoryEndpoints endpoints;
        if (recovery && (!readAccessoryEndpoints(setup_.sysfs, phone.port, endpoints) ||
                         !device->claimInterface(endpoints.interface))) {
            park(phone, "cannot establish exclusive accessory ownership for re-switch");
            return;
        }
        unsigned protocol = 0;
        int probe = 0, start = 0;
        const uint32_t started = host_.nowMs();
        const auto cancelled = [](void* host) { return static_cast<UsbHost*>(host)->stopRequested(); };
        const auto result = askAccessoryMode(*device, protocol, probe, &start, cancelled, &host_);
        if (host_.stopRequested()) {
            return;
        }
        ELOG("UsbLoop", "%s AOA on %s: probe %d, protocol %u, result %d, action %d", recovery ? "retry" : "initial",
             phone.port.c_str(), probe, protocol, result, start);
        if (denied(-probe) || denied(-start)) {
            park(phone, "AOA request denied or USB interface busy");
        } else if (result == kSwitchAsked) {
            transition_ = Transition::Switch;
            transitionSince_ = started;
        } else if (!recovery && (result == kSwitchNotAndroid || ++failures_ > kMaxAoaRetries)) {
            park(phone, "AOA probe or identity transfer refused");
        }
    }

    unsigned observe() {
        UsbPhone current;
        const bool present = readUsbDevice(setup_.sysfs, target_.port, current);
        const bool original = present && sameEnumeration(current, target_);
        const uint32_t elapsed = host_.nowMs() - transitionSince_;
        if (present && !original &&
            (!samePort(target_, current) || !compatibleSerial(target_, current) ||
             (transition_ == Transition::Switch && !current.accessory) ||
             (transition_ == Transition::Reset && (target_.serial.empty() || target_.serial != current.serial)))) {
            park(current, "device returned with contradictory evidence after USB action");
            transition_ = Transition::None;
            target_ = UsbPhone();
            return setup_.turnMs;
        }
        if (present && !original) {
            ELOG("UsbLoop", "%s: observed return after %u ms", current.port.c_str(), elapsed);
            target_ = current;
            failures_ = sessions_ = 0;
            transition_ = Transition::None;
            return 0;
        }
        if (elapsed >= setup_.returnMs) {
            AccessoryEndpoints endpoints;
            if (transition_ == Transition::Reset && resetSucceeded_ && original && current.accessory &&
                current.serial == target_.serial && current.interfaces == 1 &&
                readAccessoryEndpoints(setup_.sysfs, current.port, endpoints)) {
                ELOG("UsbLoop", "%s: USB reset succeeded without re-enumeration; reopening once", current.port.c_str());
                failures_ = 0;
                sessions_ = 1;
                transition_ = Transition::None;
                return 0;
            }
            ELOG("UsbLoop", "%s: no correlated return after %u ms", target_.port.c_str(), elapsed);
            if (present && (transition_ == Transition::Reset || !target_.accessory)) {
                park(current, "USB action observation expired");
            }
            transition_ = Transition::None;
            return setup_.turnMs;
        }
        return 20;
    }

    const UsbLoopSetup& setup_;
    UsbHost& host_;
    std::unique_ptr<UsbBridge> bridge_;
    UsbPhone target_;
    Transition transition_ = Transition::None;
    uint32_t episodeSince_ = 0, bridgeSince_ = 0, transitionSince_ = 0, claimBusySince_ = 0;
    unsigned failures_ = 0, sessions_ = 0, openingMinor_ = 0;
    bool stale_ = false, reswitched_ = false, reset_ = false, ambiguous_ = false;
    bool resetSucceeded_ = false, waitingForClaim_ = false;
    int watch_ = -1;
    std::map<std::string, UsbPhone> parked_;
    bool haveSnapshot_ = false;
    int lastScanError_ = 0;
    std::vector<std::string> lastSnapshot_;
};

}  // namespace

void runUsbLoop(const UsbLoopSetup& setup, UsbHost& host) {
    Loop(setup, host).run();
}

}  // namespace evo
