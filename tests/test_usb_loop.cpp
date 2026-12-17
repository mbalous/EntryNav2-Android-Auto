// Copyright (c) 2026 Jiraiya43
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <sys/socket.h>

#include <atomic>

#include "usb_accessory.hpp"
#include "usb_fakes.hpp"
#include "usb_loop.hpp"

namespace {

std::vector<fake::Phone*> phones;
std::atomic<unsigned> unexpectedOpens(0);
std::atomic<bool> missingNode(false);

evo::UsbDevice* openFake(unsigned bus, unsigned address) {
    if (missingNode.exchange(false)) {
        errno = ENOENT;
        return nullptr;
    }
    for (auto phone : phones) {
        if (auto device = fake::Device::open(*phone, bus, address)) {
            return device;
        }
    }
    ++unexpectedOpens;
    errno = ENOENT;
    return nullptr;
}

struct Host : evo::UsbHost {
    std::atomic<bool> stop{false}, busy{false}, discovered{false};
    std::atomic<int> fd{-1};
    std::atomic<unsigned> handed{0}, turns{0};
    std::atomic<unsigned> openingMinor{0};
    std::atomic<uint32_t> clockOffset{0};
    std::atomic<End> result{End::Unreported};
    bool stopRequested() override { return stop; }
    uint32_t nowMs() override { return fake::nowMs() + clockOffset.load(); }
    bool projectionBusy() override {
        ++turns;
        return busy;
    }
    void usbPhoneReady(int socket, unsigned minor) override {
        fd = socket;
        openingMinor = minor;
        discovered = false;
        busy = true;
        ++handed;
    }
    bool usbSessionReachedDiscovery() override { return discovered; }
    End usbSessionEnd() override { return result; }
    void endSession(End cause, bool reachedDiscovery = false) {
        discovered = reachedDiscovery;
        result = cause;
        close(fd.exchange(-1));
        busy = false;
    }
};

struct Run {
    Host host;
    evo::UsbLoopSetup setup;
    pthread_t thread;
    explicit Run(const fake::Bus& bus, const char* port = "") {
        setup.sysfs = bus.root.c_str();
        setup.port = port;
        setup.open = openFake;
        setup.turnMs = 40;
        setup.returnMs = 1500;
        unexpectedOpens = 0;
        CHECK(pthread_create(&thread, nullptr, main, this) == 0);
    }
    ~Run() {
        host.stop = true;
        pthread_join(thread, nullptr);
        const int fd = host.fd.exchange(-1);
        if (fd >= 0) {
            close(fd);
        }
        CHECK(unexpectedOpens == 0);
    }
    static void* main(void* self) {
        auto run = static_cast<Run*>(self);
        evo::runUsbLoop(run->setup, run->host);
        return nullptr;
    }
    void waitHanded(unsigned count) {
        CHECK(fake::within(4000, [&]() { return host.handed == count; }));
    }
    void waitTurns(unsigned count) {
        const unsigned before = host.turns;
        CHECK(fake::within(4000, [&]() { return host.turns - before >= count; }));
    }
};

void deduplicatedStartupSnapshot() {
    fake::Bus bus, disk;
    disk.device("1-1", 1, 9, 0x0781, 0x5567, 0, 8);
    phones.clear();
    FILE* log = tmpfile();
    CHECK(log != nullptr);
    fflush(stdout);
    const int saved = dup(STDOUT_FILENO);
    CHECK(saved >= 0 && dup2(fileno(log), STDOUT_FILENO) >= 0);
    {
        Run run(bus);
        run.waitTurns(5);
        const std::string moved = bus.root + "-offline";
        CHECK(rename(bus.root.c_str(), moved.c_str()) == 0);
        run.waitTurns(5);
        CHECK(rename(moved.c_str(), bus.root.c_str()) == 0);
        run.waitTurns(5);
        CHECK(symlink((disk.root + "/1-1:1.0").c_str(), (bus.root + "/1-1:1.0").c_str()) == 0);
        CHECK(symlink((disk.root + "/1-1").c_str(), (bus.root + "/1-1").c_str()) == 0);
        run.waitTurns(5);
    }
    fflush(stdout);
    CHECK(dup2(saved, STDOUT_FILENO) >= 0);
    close(saved);
    rewind(log);
    char text[4096] = {};
    CHECK(fread(text, 1, sizeof(text) - 1, log) > 0);
    fclose(log);
    const char* first = strstr(text, "initial USB snapshot (all ports): no port devices enumerated");
    const char* error = strstr(text, "USB sysfs scan unreadable");
    const char* recovered = strstr(text, "recovered USB snapshot (all ports): no port devices enumerated");
    const char* changed = strstr(text, "changed USB snapshot (all ports): 1 port devices, 0 descriptor candidates");
    CHECK(first && error && recovered && changed && first < error && error < recovered && recovered < changed);
    CHECK(!strstr(error + 1, "USB sysfs scan unreadable") && !strstr(changed + 1, "changed USB snapshot"));
    CHECK(strstr(changed, "1-1: VID:PID 0781:5567") && strstr(changed, "skipped: peripheral interface class"));
}

void preplugged() {
    fake::Bus bus;
    fake::Phone phone;
    phones = {&phone};
    bus.device("1-1", 1, 9, 0x0781, 0x5567, 0, 8);
    phone.plug(bus, "1-2");
    {
        Run run(bus);
        run.waitHanded(1);  // Fake START switches address but returns -ENODEV.
        CHECK(phone.count(&fake::Phone::started) == 1 && phone.count(&fake::Phone::claims) == 1);
        const uint8_t bytes[] = {0, 3, 0, 2, 0xab, 0xcd};
        CHECK(send(run.host.fd, bytes, sizeof(bytes), 0) == sizeof(bytes));
        CHECK(fake::within(2000, [&]() { return phone.received().size() == 1; }));
        phone.say(std::vector<uint8_t>(5, 0x42));
        uint8_t got[5];
        CHECK(recv(run.host.fd, got, sizeof(got), 0) == 5 && got[4] == 0x42);
    }
    CHECK(phone.count(&fake::Phone::resets) == 0 && phone.count(&fake::Phone::releases) == 1);
}

void restartWithoutUnplugging() {
    fake::Bus bus;
    fake::Phone phone;
    phone.accessoryProduct = 0x2d00;
    phone.serial = "same";
    phones = {&phone};
    phone.plug(bus, "1-1");
    for (unsigned attempt = 1; attempt <= 2; ++attempt) {
        {
            Run run(bus);
            run.waitHanded(1);
            CHECK(phone.count(&fake::Phone::started) == attempt);
        }
        CHECK(phone.count(&fake::Phone::resets) == attempt);
        CHECK(phone.count(&fake::Phone::claimedResets) == attempt);
        CHECK(phone.count(&fake::Phone::releases) == attempt);
    }
}

enum class StopCase { SessionEnded, IdentityChanged, ResetFailed, Busy };

void stopWithAccessory(StopCase test) {
    fake::Bus bus;
    fake::Phone phone;
    phone.accessoryProduct = 0x2d00;
    phone.serial = "original";
    phone.resetGoneAt = test == StopCase::ResetFailed ? 1 : 0;
    phone.held = test == StopCase::Busy;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    {
        Run run(bus);
        if (test == StopCase::Busy) {
            run.waitTurns(5);
            CHECK(phone.count(&fake::Phone::claims) == 1 && run.host.handed == 0);
        } else {
            run.waitHanded(1);
            if (test == StopCase::IdentityChanged) {
                bus.put("1-1", "serial", "different");
            } else if (test == StopCase::SessionEnded) {
                run.host.endSession(Host::End::Stop);
                CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::releases) == 1; }));
            }
        }
    }
    const unsigned resets = test == StopCase::ResetFailed ? 1 : 0;
    CHECK(phone.count(&fake::Phone::resets) == resets && phone.count(&fake::Phone::claimedResets) == resets);
    CHECK(phone.count(&fake::Phone::releases) == (test == StopCase::Busy ? 0 : 1));
}

void hotplugAndUnplugDuringHandshake() {
    fake::Bus bus;
    fake::Phone phone;
    phones = {&phone};
    Run run(bus);
    run.waitTurns(2);
    phone.plug(bus, "1-1");
    run.waitHanded(1);
    bus.remove("1-1");
    CHECK(fake::within(3000, [&]() {
        uint8_t byte;
        return recv(run.host.fd, &byte, 1, MSG_DONTWAIT) == 0;
    }));
    run.host.endSession(Host::End::Stale);
    run.waitTurns(3);
    phone.setAddress(40);
    phone.plug(bus, "1-1");
    run.waitHanded(2);
    CHECK(phone.count(&fake::Phone::resets) == 0);
}

void claimPermissionFailure() {
    fake::Bus bus;
    fake::Phone phone;
    phone.claimErrno = EACCES;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    Run run(bus);
    run.waitTurns(10);
    CHECK(phone.count(&fake::Phone::claims) == 1 && phone.count(&fake::Phone::started) == 0);
    CHECK(phone.count(&fake::Phone::resets) == 0 && run.host.handed == 0);
}

void transientClaimContention() {
    fake::Bus bus;
    fake::Phone phone;
    phone.held = true;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    Run run(bus);
    run.waitTurns(10);
    CHECK(phone.count(&fake::Phone::claims) == 1 && run.host.handed == 0);
    phone.set(&fake::Phone::held, false);
    run.host.clockOffset += 2500;
    run.waitHanded(1);
    CHECK(phone.count(&fake::Phone::claims) == 2 && phone.count(&fake::Phone::resets) == 0);
}

void delayedAccessoryEndpoints() {
    fake::Bus bus;
    fake::Phone phone;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    CHECK(unlink((bus.root + "/1-1:1.0/ep_01/bEndpointAddress").c_str()) == 0);
    Run run(bus);
    run.waitTurns(10);
    CHECK(phone.count(&fake::Phone::opens) == 0);
    bus.put("1-1:1.0/ep_01", "bEndpointAddress", "01");
    run.waitHanded(1);
}

void missingUsbfsNode() {
    fake::Bus bus;
    fake::Phone phone;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    missingNode = true;
    Run run(bus);
    run.waitHanded(1);
    CHECK(phone.count(&fake::Phone::resets) == 0 && phone.count(&fake::Phone::started) == 0);
}

void boundedProbe(int reply, unsigned failures, bool succeeds) {
    fake::Bus bus;
    fake::Phone phone;
    phone.failProbes(failures, reply);
    phones = {&phone};
    phone.plug(bus, "1-1");
    Run run(bus);
    if (succeeds) {
        run.waitHanded(1);
    } else {
        CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::protocolAsked) == 4; }));
        run.waitTurns(2);
        CHECK(phone.count(&fake::Phone::resets) == 0 && run.host.handed == 0);
    }
    CHECK(phone.count(&fake::Phone::protocolAsked) == 4 && phone.count(&fake::Phone::started) == (succeeds ? 1 : 0));
}

void rejectedProbe(bool stalled) {
    fake::Bus bus;
    fake::Phone phone;
    phone.android = !stalled;
    phone.protocolVersion = 0;
    phones = {&phone};
    phone.plug(bus, "1-1");
    Run run(bus);
    CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::protocolAsked) == 1; }));
    run.waitTurns(2);
    CHECK(phone.count(&fake::Phone::protocolAsked) == 1 && phone.count(&fake::Phone::started) == 0);
    CHECK(phone.count(&fake::Phone::resets) == 0 && run.host.handed == 0);
}

void ambiguousSelection(bool selected) {
    fake::Bus bus;
    fake::Phone first, second;
    second.setAddress(40);
    phones = {&first, &second};
    first.plug(bus, "1-1");
    second.plug(bus, "1-2");
    Run run(bus, selected ? "1-1" : "");
    if (!selected) {
        run.waitTurns(4);
        CHECK(first.count(&fake::Phone::opens) == 0);
        bus.remove("1-2");
    }
    run.waitHanded(1);
    CHECK(second.count(&fake::Phone::opens) == 0);
}

void neverSwitches() {
    fake::Bus bus;
    fake::Phone phone;
    phone.staysPut = true;
    phones = {&phone};
    phone.plug(bus, "1-1");
    Run run(bus);
    CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::started) == 1; }));
    run.host.clockOffset += 2000;
    run.waitTurns(5);
    CHECK(phone.count(&fake::Phone::started) == 1 && phone.count(&fake::Phone::resets) == 0 && run.host.handed == 0);
}

void contradictoryHandoff() {
    fake::Bus bus;
    fake::Phone phone;
    phone.serial = "original";
    phone.accessorySerial = "different";
    phones = {&phone};
    phone.plug(bus, "1-1");
    Run run(bus);
    CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::started) == 1; }));
    run.waitTurns(6);
    CHECK(run.host.handed == 0 && phone.count(&fake::Phone::claims) == 0);
}

void resetOnlyOnce() {
    fake::Bus bus;
    fake::Phone phone;
    phone.accessoryProduct = 0x2d00;
    phone.serial = "same";
    phone.staysPut = true;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    Run run(bus);
    run.waitHanded(1);
    run.host.endSession(Host::End::Stale);
    run.waitHanded(2);
    run.host.endSession(Host::End::Stale);
    CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::started) == 1; }));
    run.host.clockOffset += 2000;
    CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::resets) == 1; }));
    CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::started) == 2; }));
    run.host.clockOffset += 2000;
    run.waitTurns(5);
    CHECK(phone.count(&fake::Phone::resets) == 1 && run.host.handed == 2);
}

void recoveryAfterInPlaceReset(bool successfulRecovery) {
    fake::Bus bus;
    fake::Phone phone;
    phone.accessoryProduct = 0x2d00;
    phone.serial = "same";
    phone.staysPut = true;
    phone.resetInPlace = true;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    Run run(bus);
    const unsigned episodes = successfulRecovery ? 2 : 1;
    for (unsigned episode = 1; episode <= episodes; ++episode) {
        run.waitHanded(3 * episode - 2);
        run.host.endSession(Host::End::Stale);
        run.waitHanded(3 * episode - 1);
        run.host.endSession(Host::End::Stale);
        CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::started) == episode; }));
        run.host.clockOffset += 2000;
        CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::resets) == episode; }));
        run.waitTurns(3);
        run.host.clockOffset += 2000;
        run.waitHanded(3 * episode);
        run.host.endSession(Host::End::Stale, episode < episodes);
    }
    run.waitTurns(6);
    CHECK(phone.count(&fake::Phone::resets) == episodes && phone.count(&fake::Phone::started) == episodes &&
          run.host.handed == 3 * episodes);
}

void successfulSessionsRenewRecovery() {
    fake::Bus bus;
    fake::Phone phone;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    Run run(bus);
    run.waitHanded(1);
    run.host.endSession(Host::End::Lower16);
    run.waitHanded(2);
    for (unsigned handed = 2; handed < 5; ++handed) {
        run.host.endSession(Host::End::Idle, true);
        run.waitHanded(handed + 1);
        CHECK(run.host.openingMinor == 6);
    }
    run.host.endSession(Host::End::Idle);
    run.waitHanded(6);
    run.host.endSession(Host::End::Idle);
    run.waitTurns(6);
    CHECK(run.host.handed == 6 && phone.count(&fake::Phone::resets) == 0 && phone.count(&fake::Phone::started) == 0);
}

void deniedRecoveryStart() {
    fake::Bus bus;
    fake::Phone phone;
    phone.accessoryProduct = 0x2d00;
    phone.serial = "same";
    phone.startResult = -EBUSY;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    Run run(bus);
    run.waitHanded(1);
    run.host.endSession(Host::End::Stale);
    run.waitHanded(2);
    run.host.endSession(Host::End::Stale);
    CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::started) == 1; }));
    run.host.clockOffset += 2000;
    run.waitTurns(6);
    CHECK(phone.count(&fake::Phone::resets) == 0 && run.host.handed == 2);
}

void recoveryExhausted(Host::End cause) {
    fake::Bus bus;
    fake::Phone phone;
    phone.staysPut = true;
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    Run run(bus);
    run.waitHanded(1);
    run.host.endSession(cause);
    run.waitHanded(2);
    run.host.endSession(cause);
    if (cause == Host::End::Stale) {
        CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::started) == 1; }));
        run.host.clockOffset += 2000;
    }
    run.waitTurns(5);
    CHECK(phone.count(&fake::Phone::started) == (cause == Host::End::Stale ? 1 : 0));
    CHECK(phone.count(&fake::Phone::resets) == 0 && run.host.handed == 2);
}

void stopDuringRecovery() {
    fake::Bus bus;
    fake::Phone phone;
    phone.staysPut = true;
    phone.accessoryProduct = 0x2d00;
    phone.serial = "same";
    phones = {&phone};
    phone.plug(bus, "1-1", true);
    {
        Run run(bus);
        run.waitHanded(1);
        run.host.endSession(Host::End::Stale);
        run.waitHanded(2);
        run.host.endSession(Host::End::Stale);
        CHECK(fake::within(2000, [&]() { return phone.count(&fake::Phone::started) == 1; }));
    }
    CHECK(phone.count(&fake::Phone::started) == 1 && phone.count(&fake::Phone::resets) == 0);
}

void lowerProfileReopensOnlySameDevice() {
    fake::Bus bus;
    fake::Phone first, replacement;
    replacement.setAddress(40);
    phones = {&first, &replacement};
    first.plug(bus, "1-1", true);
    Run run(bus);
    run.waitHanded(1);
    run.host.endSession(Host::End::Lower16);
    run.waitHanded(2);
    CHECK(run.host.openingMinor == 6);
    replacement.plug(bus, "1-1", true);
    run.host.endSession(Host::End::Lower16);
    run.waitHanded(3);
    CHECK(run.host.openingMinor == 0 && first.count(&fake::Phone::resets) == 0);
}

}  // namespace

int main() {
    deduplicatedStartupSnapshot();
    preplugged();
    restartWithoutUnplugging();
    stopWithAccessory(StopCase::SessionEnded);
    stopWithAccessory(StopCase::IdentityChanged);
    stopWithAccessory(StopCase::ResetFailed);
    stopWithAccessory(StopCase::Busy);
    hotplugAndUnplugDuringHandshake();
    transientClaimContention();
    claimPermissionFailure();
    delayedAccessoryEndpoints();
    missingUsbfsNode();
    boundedProbe(-ETIMEDOUT, 3, true);
    boundedProbe(0, 3, true);
    boundedProbe(1, 3, true);
    boundedProbe(-ETIMEDOUT, 10, false);
    boundedProbe(1, 10, false);
    rejectedProbe(true);
    rejectedProbe(false);
    ambiguousSelection(false);
    ambiguousSelection(true);
    neverSwitches();
    contradictoryHandoff();
    resetOnlyOnce();
    recoveryAfterInPlaceReset(false);
    recoveryAfterInPlaceReset(true);
    successfulSessionsRenewRecovery();
    deniedRecoveryStart();
    recoveryExhausted(Host::End::Idle);
    recoveryExhausted(Host::End::Stale);
    stopDuringRecovery();
    lowerProfileReopensOnlySameDevice();
    puts("PASS wired discovery, handoff, unplug, ownership and recovery");
}
