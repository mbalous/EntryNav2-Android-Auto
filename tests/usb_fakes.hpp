// Copyright (c) 2026 Jiraiya43
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// For the USB tests: a folder shaped like /sys/bus/usb/devices and a phone behind the UsbDevice interface. No real
// device is opened.
#ifndef ENTRY_AAD_TESTS_USB_FAKES_HPP
#define ENTRY_AAD_TESTS_USB_FAKES_HPP

#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "usb_device.hpp"

#define CHECK(x)                                                         \
    do {                                                                 \
        if (!(x)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
            exit(1);                                                     \
        }                                                                \
    } while (0)

namespace fake {

inline int removeEntry(const char* path, const struct stat*, int, struct FTW*) {
    return remove(path);
}

inline uint32_t nowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint32_t>(ts.tv_sec) * 1000u + static_cast<uint32_t>(ts.tv_nsec / 1000000);
}

// The kernel's list of USB devices, in a temporary folder. Build each device aside and publish its interface first.
struct Bus {
    std::string root;
    // Serializes fake writers and tracks when the phone at a port has been replaced.
    std::recursive_mutex mu;
    std::map<std::string, unsigned> generations;
    unsigned nextGeneration;

    Bus() : nextGeneration(0) {
        char path[] = "/tmp/entry-aad-usb-XXXXXX";
        CHECK(mkdtemp(path) != nullptr);
        root = path;
    }
    ~Bus() { nftw(root.c_str(), removeEntry, 8, FTW_DEPTH | FTW_PHYS); }

    void put(const std::string& folder, const char* name, const std::string& text) {
        std::lock_guard<std::recursive_mutex> lock(mu);
        const std::string path = root + "/" + folder;
        mkdir(path.c_str(), 0700);
        FILE* f = fopen((path + "/" + name).c_str(), "w");
        CHECK(f != nullptr);
        fputs((text + "\n").c_str(), f);
        fclose(f);
    }
    static std::string number(const char* format, unsigned value) {
        char text[16];
        snprintf(text, sizeof(text), format, value);
        return text;
    }
    unsigned generation(const std::string& port) {
        std::lock_guard<std::recursive_mutex> lock(mu);
        const auto found = generations.find(port);
        return found == generations.end() ? 0 : found->second;
    }
    bool hasDevice(const std::string& port, unsigned bus, unsigned address, unsigned identity) {
        std::lock_guard<std::recursive_mutex> lock(mu);
        const std::string path = root + "/" + port;
        FILE* busFile = fopen((path + "/busnum").c_str(), "r");
        FILE* addressFile = fopen((path + "/devnum").c_str(), "r");
        unsigned foundBus = 0, foundAddress = 0;
        const bool found = busFile && addressFile && fscanf(busFile, "%u", &foundBus) == 1 &&
                           fscanf(addressFile, "%u", &foundAddress) == 1;
        if (busFile) {
            fclose(busFile);
        }
        if (addressFile) {
            fclose(addressFile);
        }
        return found && foundBus == bus && foundAddress == address && generation(port) == identity;
    }
    // Unplugged: the device and its interfaces go.
    void remove(const std::string& port) {
        std::lock_guard<std::recursive_mutex> lock(mu);
        generations.erase(port);
        std::vector<std::string> gone;
        DIR* dir = opendir(root.c_str());
        CHECK(dir != nullptr);
        while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name == port || name.compare(0, port.size() + 1, port + ":") == 0) {
                gone.push_back(name);
            }
        }
        closedir(dir);
        for (size_t i = 0; i < gone.size(); ++i) {
            nftw((root + "/" + gone[i]).c_str(), removeEntry, 8, FTW_DEPTH | FTW_PHYS);
        }
    }
    // A device with one interface of that class.
    void device(const std::string& port, unsigned bus, unsigned address, unsigned vendor, unsigned product,
                unsigned deviceClass, unsigned interfaceClass) {
        std::lock_guard<std::recursive_mutex> lock(mu);
        moveIn(describe(bus, address, vendor, product, deviceClass, interfaceClass), port);
    }
    // A phone in accessory mode: interface 0 with its two bulk endpoints, as the kernel shows them.
    void accessory(const std::string& port, unsigned bus, unsigned address, unsigned product = 0x2d01) {
        std::lock_guard<std::recursive_mutex> lock(mu);
        const std::string aside = describe(bus, address, 0x18d1, product, 0, 0xff);
        put(aside + "/interface", "bInterfaceSubClass", "ff");
        endpoint(aside + "/interface/ep_81", "81");
        endpoint(aside + "/interface/ep_01", "01");
        moveIn(aside, port);
    }

private:
    std::string describe(unsigned bus, unsigned address, unsigned vendor, unsigned product, unsigned deviceClass,
                         unsigned interfaceClass) {
        std::string path = root + "/.new-XXXXXX";
        CHECK(mkdtemp(&path[0]) != nullptr);
        const std::string aside = path.substr(root.size() + 1);
        put(aside + "/device", "busnum", number("%u", bus));
        put(aside + "/device", "devnum", number("%u", address));
        put(aside + "/device", "idVendor", number("%04x", vendor));
        put(aside + "/device", "idProduct", number("%04x", product));
        put(aside + "/device", "bDeviceClass", number("%02x", deviceClass));
        put(aside + "/device", "bNumInterfaces", "1");
        put(aside + "/interface", "bInterfaceClass", number("%02x", interfaceClass));
        put(aside + "/interface", "bInterfaceNumber", "00");
        put(aside + "/interface", "bInterfaceSubClass", "01");
        return aside;
    }
    void endpoint(const std::string& folder, const char* address) {
        put(folder, "bEndpointAddress", address);
        put(folder, "bmAttributes", "02");
        put(folder, "wMaxPacketSize", "0200");
    }
    void moveIn(const std::string& aside, const std::string& port) {
        remove(port);
        CHECK(rename((root + "/" + aside + "/interface").c_str(), (root + "/" + port + ":1.0").c_str()) == 0);
        CHECK(rename((root + "/" + aside + "/device").c_str(), (root + "/" + port).c_str()) == 0);
        CHECK(rmdir((root + "/" + aside).c_str()) == 0);
        generations[port] = ++nextGeneration;
    }
};

struct Lock {
    pthread_mutex_t& mutex;
    explicit Lock(pthread_mutex_t& m) : mutex(m) { pthread_mutex_lock(&mutex); }
    ~Lock() { pthread_mutex_unlock(&mutex); }
};

// A phone: what the tests make it do, and what the code under test did to it. With a bus, it moves on it as a real
// phone does: to accessory mode when told to start, back to its own identity when reset.
struct Phone {
    // Runtime state: lock phone before bus; initial configuration happens before worker startup.
    pthread_mutex_t mu;
    int wake[2];
    Bus* bus;
    std::string port, serial, accessorySerial;
    unsigned busNumber, address, vendor, product, generation;
    bool android;    // answers the accessory protocol request
    bool held;       // another program holds interface 0 (EBUSY)
    int claimErrno;  // non-zero: claimInterface fails with this errno (overrides held)
    int readStatus;
    int startResult = 0;
    bool resetInPlace = false;
    bool emptyReads = false;
    bool shortWrite = false;
    bool unplugged;  // the device left: transfers never come back
    bool stuckOut;   // takes no data
    bool staysPut;   // takes the request to start as an accessory, and never becomes one
    unsigned accessoryProduct = 0x2d01;
    unsigned opens, protocolAsked, started, resets, claims, releases, submissions;
    unsigned claimedResets = 0;
    unsigned probeFailures, protocolVersion;
    unsigned resetGoneAt;
    bool resetGoneReenumerates;
    int probeFailureResult;
    std::vector<std::string> strings;
    std::deque<std::vector<uint8_t>> toCar;     // what the phone sends, one transfer each
    std::vector<std::vector<uint8_t>> fromCar;  // each transfer received

    Phone()
        : bus(nullptr),
          busNumber(1),
          address(2),
          vendor(0x04e8),
          product(0x6860),
          generation(0),
          android(true),
          held(false),
          claimErrno(0),
          readStatus(0),
          unplugged(false),
          stuckOut(false),
          staysPut(false),
          opens(0),
          protocolAsked(0),
          started(0),
          resets(0),
          claims(0),
          releases(0),
          submissions(0),
          probeFailures(0),
          protocolVersion(2),
          resetGoneAt(0),
          resetGoneReenumerates(false),
          probeFailureResult(-ETIMEDOUT) {
        pthread_mutex_init(&mu, nullptr);
        CHECK(pipe2(wake, O_NONBLOCK | O_CLOEXEC) == 0);
    }
    ~Phone() {
        close(wake[0]);
        close(wake[1]);
        pthread_mutex_destroy(&mu);
    }
    void notify() {
        const char byte = 0;
        if (write(wake[1], &byte, 1) < 0) {
            // Full: the reader is already told.
        }
    }
    void plug(Bus& b, const std::string& p, bool asAccessory = false) {
        Lock lock(mu);
        std::lock_guard<std::recursive_mutex> busLock(b.mu);
        bus = &b;
        port = p;
        if (asAccessory) {
            bus->accessory(port, busNumber, address, accessoryProduct);
        } else {
            bus->device(port, busNumber, address, vendor, product, 0, 6);
        }
        if (!serial.empty()) {
            bus->put(port, "serial", serial);
        }
        generation = bus->generation(port);
    }
    void say(const std::vector<uint8_t>& bytes) {
        Lock lock(mu);
        toCar.push_back(bytes);
        notify();
    }
    void set(bool Phone::*flag, bool value) {
        Lock lock(mu);
        this->*flag = value;
        notify();
    }
    void setAddress(unsigned value) {
        Lock lock(mu);
        address = value;
    }
    void failProbes(unsigned count, int result) {
        Lock lock(mu);
        probeFailures = count;
        probeFailureResult = result;
    }
    unsigned count(unsigned Phone::*counter) {
        Lock lock(mu);
        return this->*counter;
    }
    std::vector<std::vector<uint8_t>> received() {
        Lock lock(mu);
        return fromCar;
    }
    void failRead(int status) {
        Lock lock(mu);
        readStatus = status;
        notify();
    }
};

class Device : public evo::UsbDevice {
public:
    explicit Device(Phone& phone) : phone_(phone) {
        Lock lock(phone_.mu);
        address_ = phone_.address;
        bus_ = phone_.bus;
        generation_ = phone_.generation;
        ++phone_.opens;
    }
    static Device* open(Phone& phone, unsigned bus, unsigned address) {
        Lock lock(phone.mu);
        if (phone.unplugged || !phone.bus || phone.busNumber != bus || phone.address != address) {
            return nullptr;
        }
        std::lock_guard<std::recursive_mutex> busLock(phone.bus->mu);
        if (!phone.bus->hasDevice(phone.port, bus, address, phone.generation)) {
            return nullptr;
        }
        return new Device(phone, address);
    }
    int control(uint8_t type, uint8_t request, uint16_t, uint16_t index, uint8_t* data, uint16_t size,
                unsigned) override {
        Lock lock(phone_.mu);
        std::unique_lock<std::recursive_mutex> busLock = lockBus();
        if (!present()) {
            return -ENODEV;
        }
        if (request == 51) {
            ++phone_.protocolAsked;
            phone_.strings.clear();  // a new identification starts
            if (!phone_.android || type != 0xc0 || size != 2) {
                return -EPIPE;
            }
            if (phone_.probeFailures) {
                --phone_.probeFailures;
                if (phone_.probeFailureResult == 1) {
                    data[0] = static_cast<uint8_t>(phone_.protocolVersion);
                }
                return phone_.probeFailureResult;
            }
            data[0] = static_cast<uint8_t>(phone_.protocolVersion);
            data[1] = static_cast<uint8_t>(phone_.protocolVersion >> 8);
            return 2;
        }
        if (request == 52) {
            CHECK(type == 0x40 && index == phone_.strings.size() && size > 0 && data[size - 1] == 0);
            phone_.strings.push_back(reinterpret_cast<const char*>(data));
            return size;
        }
        CHECK(request == 53 && type == 0x40 && size == 0);
        ++phone_.started;
        if (phone_.startResult) {
            return phone_.startResult;
        }
        if (phone_.staysPut) {
            return 0;
        }
        if (phone_.bus) {
            phone_.bus->accessory(phone_.port, phone_.busNumber, ++phone_.address, phone_.accessoryProduct);
            const auto& serial = phone_.accessorySerial.empty() ? phone_.serial : phone_.accessorySerial;
            if (!serial.empty()) {
                phone_.bus->put(phone_.port, "serial", serial);
            }
            phone_.generation = phone_.bus->generation(phone_.port);
        }
        return -ENODEV;  // as when the phone leaves before it acknowledges
    }
    bool claimInterface(unsigned number) override {
        Lock lock(phone_.mu);
        std::unique_lock<std::recursive_mutex> busLock = lockBus();
        if (!present()) {
            errno = ENODEV;
            return false;
        }
        CHECK(number == 0);
        ++phone_.claims;
        if (phone_.claimErrno != 0) {
            errno = phone_.claimErrno;
            return false;
        }
        if (phone_.held) {
            errno = EBUSY;
            return false;
        }
        claimed_ = true;
        return true;
    }
    void releaseInterface(unsigned number) override {
        Lock lock(phone_.mu);
        CHECK(number == 0);
        claimed_ = false;
        ++phone_.releases;
    }
    bool reset() override {
        Lock lock(phone_.mu);
        std::unique_lock<std::recursive_mutex> busLock = lockBus();
        if (!present()) {
            errno = ENODEV;
            return false;
        }
        ++phone_.resets;
        if (claimed_) {
            ++phone_.claimedResets;
        }
        phone_.strings.clear();
        if (phone_.resetInPlace) {
            return true;
        }
        if (phone_.resets == phone_.resetGoneAt) {
            if (phone_.resetGoneReenumerates && phone_.bus) {
                phone_.held = false;
                phone_.bus->device(phone_.port, phone_.busNumber, ++phone_.address, phone_.vendor, phone_.product, 0,
                                   6);
                phone_.generation = phone_.bus->generation(phone_.port);
            }
            errno = ENODEV;
            return false;
        }
        if (phone_.bus) {
            phone_.bus->device(phone_.port, phone_.busNumber, ++phone_.address, phone_.vendor, phone_.product, 0, 6);
            if (!phone_.serial.empty()) {
                phone_.bus->put(phone_.port, "serial", phone_.serial);
            }
            phone_.generation = phone_.bus->generation(phone_.port);
        }
        return true;
    }
    bool submit(evo::UsbTransfer* transfer) override {
        Lock lock(phone_.mu);
        std::unique_lock<std::recursive_mutex> busLock = lockBus();
        if (!present()) {
            errno = ENODEV;
            return false;
        }
        pending_.push_back(transfer);
        ++phone_.submissions;
        phone_.notify();
        return true;
    }
    evo::UsbTransfer* reap() override {
        Lock lock(phone_.mu);
        std::unique_lock<std::recursive_mutex> busLock = lockBus();
        char bytes[64];
        while (read(phone_.wake[0], bytes, sizeof(bytes)) > 0) {
        }
        if (!present()) {
            return nullptr;
        }
        for (size_t i = 0; i < pending_.size(); ++i) {
            evo::UsbTransfer* transfer = pending_[i];
            if (cancelled_.count(transfer)) {
                cancelled_.erase(transfer);
                transfer->status = -ENOENT;
                transfer->done = 0;
            } else if (transfer->endpoint & 0x80) {
                if (phone_.readStatus) {
                    transfer->status = phone_.readStatus;
                    transfer->done = 0;
                    pending_.erase(pending_.begin() + i);
                    return transfer;
                }
                if (phone_.toCar.empty()) {
                    if (!phone_.emptyReads) {
                        continue;
                    }
                    transfer->done = 0;
                } else {
                    const std::vector<uint8_t> bytesIn = phone_.toCar.front();
                    phone_.toCar.pop_front();
                    CHECK(bytesIn.size() <= transfer->data.size());
                    memcpy(&transfer->data[0], bytesIn.data(), bytesIn.size());
                    transfer->done = bytesIn.size();
                }
                transfer->status = 0;
            } else {
                if (phone_.stuckOut) {
                    continue;
                }
                transfer->done = phone_.shortWrite ? transfer->data.size() / 2 : transfer->data.size();
                phone_.fromCar.emplace_back(transfer->data.begin(), transfer->data.begin() + transfer->done);
                transfer->status = 0;
            }
            pending_.erase(pending_.begin() + i);
            phone_.notify();
            return transfer;
        }
        return nullptr;
    }
    void cancel(evo::UsbTransfer* transfer) override {
        Lock lock(phone_.mu);
        cancelled_.insert(transfer);
        phone_.notify();
    }
    bool gone() const override {
        Lock lock(phone_.mu);
        std::unique_lock<std::recursive_mutex> busLock = lockBus();
        return !present();
    }
    int waitFd() const override { return phone_.wake[0]; }
    short waitEvents() const override { return POLLIN; }

private:
    Device(Phone& phone, unsigned address)
        : phone_(phone), address_(address), bus_(phone.bus), generation_(phone.generation) {
        ++phone_.opens;
    }
    // Lock phone before bus, keeping presence checks atomic with re-enumeration.
    std::unique_lock<std::recursive_mutex> lockBus() const {
        return phone_.bus ? std::unique_lock<std::recursive_mutex>(phone_.bus->mu)
                          : std::unique_lock<std::recursive_mutex>();
    }
    bool present() const {
        return !phone_.unplugged && phone_.address == address_ && phone_.bus == bus_ &&
               phone_.generation == generation_ &&
               (!bus_ || bus_->hasDevice(phone_.port, phone_.busNumber, address_, generation_));
    }

    Phone& phone_;
    unsigned address_;
    Bus* bus_;
    unsigned generation_;
    bool claimed_ = false;
    std::vector<evo::UsbTransfer*> pending_;
    std::set<evo::UsbTransfer*> cancelled_;
};

// True once `done()` is, within the time given.
template <typename Done>
bool within(unsigned ms, Done done) {
    const uint32_t begin = nowMs();
    while (!done()) {
        if (nowMs() - begin >= ms) {
            return false;
        }
        usleep(5000);
    }
    return true;
}

}  // namespace fake

#endif
