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

int watchUsb(const char* sysfs) {
    if (strcmp(sysfs, "/sys/bus/usb/devices") != 0) {
        return -1;
    }
    const int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) {
        return -1;
    }
    sockaddr_nl address = {};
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
        reswitched_ = reset_ = stale_ = false;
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
        for (auto it = parked_.begin(); it != parked_.end();) {
            UsbPhone now;
            if (!readUsbDevice(setup_.sysfs, it->first, now) || !sameEnumeration(now, it->second)) {
                parked_.erase(it++);
            } else {
                ++it;
            }
        }
        std::vector<UsbPhone> phones, skipped;
        listUsbPhones(setup_.sysfs, setup_.port, phones, &skipped);
        logCandidates(phones, skipped);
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

    void logCandidates(const std::vector<UsbPhone>& phones, const std::vector<UsbPhone>& skipped) {
        std::map<std::string, UsbPhone> next;
        for (size_t i = 0; i < phones.size() + skipped.size(); ++i) {
            const bool eligible = i < phones.size();
            const UsbPhone& phone = eligible ? phones[i] : skipped[i - phones.size()];
            auto old = observed_.find(phone.port);
            if (old == observed_.end() || !sameEnumeration(phone, old->second) ||
                eligible != (eligible_.count(phone.port) != 0)) {
                ELOG("UsbLoop", "%s on %s: bus %u, address %u, %04x:%04x%s", eligible ? "candidate" : "skipped",
                     phone.port.c_str(), phone.bus, phone.address, phone.vendor, phone.product,
                     phone.accessory ? " (accessory)" : "");
            }
            next[phone.port] = phone;
        }
        for (const auto& old : observed_) {
            if (!next.count(old.first)) {
                ELOG("UsbLoop", "device on %s disappeared from sysfs", old.first.c_str());
            }
        }
        observed_.swap(next);
        eligible_.clear();
        for (const auto& phone : phones) {
            eligible_[phone.port] = true;
        }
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
        if (why == EACCES || why == EPERM || ++failures_ >= 4) {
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
            if (elapsed >= 30000 && end == UsbHost::End::Stale) {
                begin(target_);
                sessions_ = 1;
            }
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
        AccessoryEndpoints endpoints;
        if (!readAccessoryEndpoints(setup_.sysfs, phone.port, endpoints)) {
            openFailed(phone, EAGAIN);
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
        bridge_.reset(new UsbBridge(device.release(), endpoints, fds[0], phone.port, phone.bus, phone.address));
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
        const int error = device->reset() ? 0 : errno;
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
        ELOG("UsbLoop", "%s AOA on %s: probe %d, protocol %u, result %d, action %d", recovery ? "retry" : "initial",
             phone.port.c_str(), probe, protocol, result, start);
        if (result == kSwitchAsked) {
            transition_ = Transition::Switch;
            transitionSince_ = started;
        } else if (denied(-probe) || denied(-start) ||
                   (!recovery && ((result == kSwitchNotAndroid && probe != -EPIPE) || ++failures_ >= 4))) {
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
        AccessoryEndpoints endpoints;
        if (present && !original &&
            (!current.accessory || readAccessoryEndpoints(setup_.sysfs, current.port, endpoints))) {
            ELOG("UsbLoop", "%s: observed return after %u ms", current.port.c_str(), elapsed);
            target_ = current;
            failures_ = sessions_ = 0;
            transition_ = Transition::None;
            return 0;
        }
        if (elapsed >= setup_.returnMs) {
            ELOG("UsbLoop", "%s: no correlated return after %u ms", target_.port.c_str(), elapsed);
            if (present && (transition_ == Transition::Reset || !target_.accessory || !original)) {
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
    uint32_t episodeSince_ = 0, bridgeSince_ = 0, transitionSince_ = 0;
    unsigned failures_ = 0, sessions_ = 0, openingMinor_ = 0;
    bool stale_ = false, reswitched_ = false, reset_ = false, ambiguous_ = false;
    int watch_ = -1;
    std::map<std::string, UsbPhone> parked_, observed_;
    std::map<std::string, bool> eligible_;
};

}  // namespace

void runUsbLoop(const UsbLoopSetup& setup, UsbHost& host) {
    Loop(setup, host).run();
}

}  // namespace evo
