// Copyright (c) 2026 Jiraiya43
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The USB bridge's thread (see usb_bridge.hpp): one loop, never blocked on one side while the other has work.
#include "usb_bridge.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <utility>
#include <vector>

#include "evo_log.hpp"

namespace evo {
namespace {

// The phone writes at most 16 KiB at a time; a multiple of every packet size, so a transfer never overflows.
const size_t kReadSize = 16384;
// A frame the phone does not take: it is gone, or its Android Auto stopped reading.
const uint32_t kWriteLimitMs = 5000;
const int kPollMs = 500;
const uint32_t kCancelMs = 300;
const char kSessionClosed[] = "session closed";
const char kStopped[] = "stopped";

// Maximum local write-unit size (64 KiB payload plus room for its envelope).
const size_t kWriteUnit = 65536 + 16;

}  // namespace

UsbBridge::UsbBridge(UsbDevice* device, const AccessoryEndpoints& endpoints, int socketFd, const std::string& port,
                     unsigned bus, unsigned address, std::function<bool()> resetOnStop)
    : device_(device),
      endpoints_(endpoints),
      port_(port),
      bus_(bus),
      address_(address),
      resetOnStop_(std::move(resetOnStop)),
      socket_(socketFd),
      wake_{-1, -1},
      thread_(0),
      started_(false),
      stop_(false),
      finished_(false),
      end_(End::None),
      fromPhone_(0),
      toPhone_(0) {}

UsbBridge::~UsbBridge() {
    stop_ = true;
    if (started_) {
        const char byte = 0;
        if (write(wake_[1], &byte, 1) < 0) {
            // The thread still sees stop_ at its next turn.
        }
        pthread_join(thread_, nullptr);
    } else {
        if (device_) {
            device_->releaseInterface(endpoints_.interface);
        }
        delete device_;
        if (socket_ >= 0) {
            close(socket_);
        }
    }
    if (wake_[0] >= 0) {
        close(wake_[0]);
        close(wake_[1]);
    }
}

bool UsbBridge::start() {
    if (pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0) {
        wake_[0] = wake_[1] = -1;
        return false;
    }
    started_ = pthread_create(&thread_, nullptr, &UsbBridge::threadMain, this) == 0;
    return started_;
}

void* UsbBridge::threadMain(void* self) {
    static_cast<UsbBridge*>(self)->run();
    return nullptr;
}

void UsbBridge::run() {
    ELOG("UsbBridge", "phone on %s (bus %u, address %u): in 0x%02x, out 0x%02x, packets of %u", port_.c_str(), bus_,
         address_, endpoints_.in, endpoints_.out, endpoints_.outPacket);
    const char* why = carry();
    char resetStatus[64] = {};
    if (device_ && (end_ == End::Stop || end_ == End::Session) && resetOnStop_ && resetOnStop_() && !device_->gone()) {
        // The transfers have drained and we still own the interface; don't reopen it after release.
        if (device_->reset()) {
            snprintf(resetStatus, sizeof(resetStatus), "; USB reset requested");
        } else {
            snprintf(resetStatus, sizeof(resetStatus), "; USB reset failed: errno %d", errno);
        }
    }
    ELOG("UsbBridge", "ended: %s; %llu bytes from the phone, %llu to it%s", why,
         static_cast<unsigned long long>(fromPhone_.load()), static_cast<unsigned long long>(toPhone_.load()),
         resetStatus);
    if (device_) {
        device_->releaseInterface(endpoints_.interface);
        delete device_;
        device_ = nullptr;
    }
    shutdown(socket_, SHUT_RDWR);
    close(socket_);
    socket_ = -1;
    finished_ = true;
}

void UsbBridge::noteUsbError(int error) {
    if (error == ENODEV || error == ESHUTDOWN) {
        end_ = End::Detached;
    } else if (end_ != End::Detached && (error == EACCES || error == EPERM)) {
        end_ = End::Permission;
    }
}

const char* UsbBridge::carry() {
    UsbTransfer in, out, empty;
    in.endpoint = endpoints_.in;
    in.data.resize(kReadSize);
    out.endpoint = empty.endpoint = endpoints_.out;
    bool reading = false;
    UsbTransfer* writing = nullptr;
    uint32_t writingSince = 0;
    unsigned readTimeouts = 0;
    std::vector<uint8_t> forSession;  // read from the phone, not yet taken by the socket
    size_t forSessionAt = 0;
    const char* why = nullptr;
    while (!why && !stop_) {
        // One read in flight, unless the session has not yet taken the last one: the phone then waits, as on TCP.
        if (!reading && forSessionAt == forSession.size()) {
            if (!device_->submit(&in)) {
                const int error = errno;
                ELOG("UsbBridge", "submit read endpoint 0x%02x failed: errno %d", in.endpoint, error);
                noteUsbError(error);
                why = "read refused";
                break;
            }
            reading = true;
        }
        if (!writing && !out.data.empty()) {
            if (!device_->submit(&out)) {
                const int error = errno;
                ELOG("UsbBridge", "submit write endpoint 0x%02x failed: errno %d", out.endpoint, error);
                noteUsbError(error);
                why = "write refused";
                break;
            }
            writing = &out;
            writingSince = monoMs();
        }
        bool reaped = false;
        while (UsbTransfer* transfer = device_->reap()) {
            reaped = true;
            if (transfer == &in) {
                reading = false;
                if (transfer->status == -ETIMEDOUT && !transfer->done && ++readTimeouts <= 3) {
                    continue;
                }
                if (transfer->status || transfer->done > in.data.size()) {
                    ELOG("UsbBridge", "read endpoint 0x%02x completion status %d", transfer->endpoint,
                         transfer->status);
                    noteUsbError(-transfer->status);
                    why = "read failed";
                } else {
                    readTimeouts = 0;
                    forSession.assign(in.data.begin(), in.data.begin() + in.done);
                    forSessionAt = 0;
                    fromPhone_ += in.done;
                }
            } else {
                writing = nullptr;
                if (transfer->status || transfer->done != transfer->data.size()) {
                    ELOG("UsbBridge", "write endpoint 0x%02x completion status %d, %zu of %zu bytes",
                         transfer->endpoint, transfer->status, transfer->done, transfer->data.size());
                    noteUsbError(-transfer->status);
                    why = "write failed";
                } else {
                    toPhone_ += transfer->done;
                    // Finish a packet-aligned unit only after the payload is confirmed whole.
                    if (!why && transfer == &out && out.data.size() % endpoints_.outPacket == 0) {
                        if (device_->submit(&empty)) {
                            writing = &empty;
                        } else {
                            const int error = errno;
                            ELOG("UsbBridge", "submit empty write endpoint 0x%02x failed: errno %d", empty.endpoint,
                                 error);
                            noteUsbError(error);
                            why = "write refused";
                        }
                    }
                }
            }
        }
        if (reaped && !writing) {
            out.data.clear();
        }
        if (device_->gone()) {
            end_ = End::Detached;
            why = "USB device disappeared";
        }
        if (why) {
            break;
        }
        if (forSessionAt < forSession.size()) {
            const ssize_t n =
                send(socket_, &forSession[forSessionAt], forSession.size() - forSessionAt, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n == static_cast<ssize_t>(forSession.size() - forSessionAt)) {
                forSessionAt = forSession.size();
            } else if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                why = n >= 0 ? "local packet delivery incomplete" : kSessionClosed;
                continue;
            }
        }
        pollfd fds[3];
        fds[0].fd = device_->waitFd();
        fds[0].events = reading || writing ? device_->waitEvents() : 0;
        fds[1].fd = socket_;
        fds[1].events = (writing ? 0 : POLLIN) | (forSessionAt < forSession.size() ? POLLOUT : 0);
        fds[2].fd = wake_[0];
        fds[2].events = POLLIN;
        fds[0].revents = fds[1].revents = fds[2].revents = 0;
        // Check local writes even if the phone always has another read ready.
        const int timeout = !reading && forSessionAt == forSession.size() ? 0 : kPollMs;
        if (poll(fds, 3, timeout) < 0 && errno != EINTR) {
            const int error = errno;
            ELOG("UsbBridge", "poll failed: errno %d", error);
            why = "poll failed";
            continue;
        }
        if (fds[1].revents & POLLIN) {
            out.data.resize(kWriteUnit);
            const ssize_t n = recv(socket_, out.data.data(), out.data.size(), MSG_DONTWAIT | MSG_TRUNC);
            if (n > 0 && static_cast<size_t>(n) <= out.data.size()) {
                out.data.resize(static_cast<size_t>(n));
            } else if (n > 0) {
                why = "oversized local write unit";
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                why = kSessionClosed;
            } else {
                out.data.clear();
            }
        } else if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            why = kSessionClosed;
        }
        if ((fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) && !(fds[0].revents & device_->waitEvents())) {
            if (fds[0].revents & POLLHUP) {
                end_ = End::Detached;
            }
            why = "USB poll ended";
        }
        if (!why && writing && monoMs() - writingSince >= kWriteLimitMs) {
            why = "the phone takes no data";
        }
    }
    if (!why) {
        why = kStopped;
    }
    if (end_ == End::None) {
        end_ = why == kStopped ? End::Stop : why == kSessionClosed ? End::Session : End::Transfer;
    }
    // The transfers in flight point into this function's buffers: get them back before leaving.
    if (reading) {
        device_->cancel(&in);
    }
    if (writing) {
        device_->cancel(writing);
    }
    const uint32_t begin = monoMs();
    while ((reading || writing) && !device_->gone() && monoMs() - begin < kCancelMs) {
        UsbTransfer* transfer = device_->reap();
        if (!transfer) {
            usleep(5000);
        } else if (transfer == &in) {
            reading = false;
        } else {
            writing = nullptr;
        }
    }
    if (reading || writing) {
        // Still held by the kernel: closing the device takes them back, and it must come before the buffers go.
        device_->releaseInterface(endpoints_.interface);
        delete device_;
        device_ = nullptr;
    }
    return why;
}

}  // namespace evo
