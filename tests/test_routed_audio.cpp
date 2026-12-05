// Copyright (c) 2026 mbalous
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

#include <vector>

#include "audio_player.hpp"
#include "audio_route.hpp"
#include "audio_test_util.hpp"
#include "evo_log.hpp"

struct Message {
    uint16_t function;
    uint32_t op;
    std::vector<uint8_t> data;
};

class Port : public evo::VmostPort {
public:
    std::vector<Message> messages;
    int send(evo::VmostMsgOut& m) override {
        Message message = {m.fkt, m.op, std::vector<uint8_t>(m.data, m.data + m.len)};
        messages.push_back(message);
        return 0;
    }
    int shadow(uint8_t, uint8_t, bool) override { return 0; }
    void pump(int) override {}
};

static void table(evo::AudioRoute& route, std::initializer_list<uint16_t> active) {
    std::vector<uint8_t> bytes(2, 0);
    for (uint16_t id : active) {
        bytes.push_back(static_cast<uint8_t>(id >> 8));
        bytes.push_back(static_cast<uint8_t>(id));
        bytes.push_back(0);
    }
    evo::VmostMsgView message = {0, 3, 0, 0xC03, 0xC, static_cast<uint16_t>(bytes.size()), &bytes[0]};
    route.onMessage(message);
}

static void answer(evo::AudioRoute& route, const Message& sent) {
    assert(sent.op == 6 && sent.data.size() == 4);
    evo::VmostMsgView message = {0, 3, 0, sent.function, 0xD, 2, &sent.data[0]};
    route.onMessage(message);
}

static void waitRequest(evo::AudioRoute& route, Port& port, size_t count) {
    for (unsigned i = 0; i < 200 && port.messages.size() < count; ++i) {
        route.tick(evo::monoMs(), port);
        usleep(10000);
    }
    assert(port.messages.size() == count);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    assert(lib);
    typedef int (*Get)();
    typedef void (*Set)(int);
    Get written = nullptr, promptWritten = nullptr, promptDelayChecks = nullptr, promptDropped = nullptr;
    Set error = nullptr, promptDelay = nullptr, stuck = nullptr;
    *reinterpret_cast<void**>(&written) = dlsym(lib, "fake_audio_written");
    *reinterpret_cast<void**>(&promptWritten) = dlsym(lib, "fake_audio_prompt_written");
    *reinterpret_cast<void**>(&error) = dlsym(lib, "fake_audio_error");
    *reinterpret_cast<void**>(&promptDelay) = dlsym(lib, "fake_audio_prompt_delay");
    *reinterpret_cast<void**>(&promptDelayChecks) = dlsym(lib, "fake_audio_prompt_delay_checks");
    *reinterpret_cast<void**>(&promptDropped) = dlsym(lib, "fake_audio_prompt_dropped");
    *reinterpret_cast<void**>(&stuck) = dlsym(lib, "fake_audio_stuck");
    assert(written && promptWritten && error && promptDelay && promptDelayChecks && promptDropped && stuck);

    evo::AudioRoute route;
    Port port;
    route.enable(true);
    route.tick(evo::monoMs(), port);
    table(route, {1});
    route.tick(evo::monoMs(), port);
    assert(route.ready());
    evo::AudioPlayer player;
    assert(!player.startRouted(route, "missing", "prompt", argv[1]));
    assert(player.startRouted(route, "test", "prompt", argv[1]));
    const uint8_t voice[] = {1, 0, 2, 0};
    promptDelay(6);
    evo::AudioPlayer::stream(8, 1, 0, true, &player);
    const uint64_t voiceMarker = submitAudio(player, 8, 1, voice, sizeof(voice));
    assert(voiceMarker == 6);
    evo::AudioPlayer::stream(8, 1, 0, false, &player);  // the route may be granted after STOP
    waitRequest(route, port, 2);
    assert(port.messages.back().function == 0xC03);
    table(route, {1});
    route.tick(evo::monoMs(), port);
    assert(port.messages.back().function == 0x53 && port.messages.back().data[3] == 0x1A);
    answer(route, port.messages.back());
    route.tick(evo::monoMs(), port);
    table(route, {1, 0x31A});
    route.tick(evo::monoMs(), port);
    for (unsigned i = 0; i < 200 && promptWritten() < 6; ++i) {
        usleep(10000);
    }
    assert(promptWritten() == 6 && written() == 0);

    const int drops = promptDropped();
    for (unsigned i = 0; i < 100 && !promptDelayChecks(); ++i) {
        usleep(10000);
    }
    assert(promptDelayChecks() && promptDropped() == drops);
    const int checks = promptDelayChecks();
    evo::AudioPlayer::stream(9, 2, 0, true, &player);
    for (unsigned i = 0; i < 100 && promptDelayChecks() == checks; ++i) {
        usleep(10000);
    }
    assert(promptDelayChecks() > checks && promptDropped() == drops);
    promptDelay(0);
    for (unsigned i = 0; i < 100 && promptDropped() == drops; ++i) {
        usleep(10000);
    }
    assert(promptDropped() == drops + 1);

    player.setCall(true);
    evo::AudioPlayer::data(8, 1, voice, sizeof(voice), &player);
    usleep(50000);
    assert(promptWritten() == 6);
    route.tick(evo::monoMs() + 1100, port);
    assert(port.messages.back().function == 0xC03);
    table(route, {1, 0x31A});
    route.tick(evo::monoMs() + 1101, port);
    assert(port.messages.back().function == 0x54);
    answer(route, port.messages.back());
    route.tick(evo::monoMs() + 1102, port);
    table(route, {1});
    route.tick(evo::monoMs() + 1103, port);

    player.setCall(false);
    const uint8_t music[] = {1, 0, 2, 0, 3, 0, 4, 0};
    evo::AudioPlayer::stream(8, 1, 0, false, &player);
    evo::AudioPlayer::stream(9, 2, 0, true, &player);
    submitAudio(player, 9, 2, music, sizeof(music));
    const size_t next = port.messages.size() + 1;
    waitRequest(route, port, next);
    table(route, {1});
    route.tick(evo::monoMs(), port);
    assert(port.messages.back().function == 0x53 && port.messages.back().data[3] == 0x15);
    answer(route, port.messages.back());
    route.tick(evo::monoMs(), port);
    table(route, {0x315});
    route.tick(evo::monoMs(), port);
    for (unsigned i = 0; i < 200 && written() < 2; ++i) {
        usleep(10000);
    }
    assert(written() == 2 && player.failure() == 0);
    error(-EIO);
    submitAudio(player, 9, 2, music, sizeof(music));
    for (unsigned i = 0; i < 200 && !player.failure(); ++i) {
        usleep(10000);
    }
    assert(player.failure() == -EIO);
    player.stop();

    route.tick(evo::monoMs() + 1200, port);
    table(route, {0x315});
    route.tick(evo::monoMs() + 1201, port);
    assert(port.messages.back().function == 0x54);
    answer(route, port.messages.back());
    route.tick(evo::monoMs() + 1202, port);
    table(route, {});
    route.tick(evo::monoMs() + 1203, port);
    assert(port.messages.back().function == 0x53);  // the FM source was displaced by music
    answer(route, port.messages.back());
    route.tick(evo::monoMs() + 1204, port);
    route.finish(port);
    evo::AudioRoute missingPromptRoute;
    evo::AudioPlayer missingPrompt;
    assert(missingPrompt.startRouted(missingPromptRoute, "test", "missing", argv[1]));
    evo::AudioPlayer::stream(8, 3, 0, true, &missingPrompt);
    submitAudio(missingPrompt, 8, 3, voice, sizeof(voice));
    for (unsigned i = 0; i < 200 && !missingPrompt.failure(); ++i) {
        usleep(10000);
    }
    assert(missingPrompt.failure() == -EIO);
    missingPrompt.stop();

    evo::AudioRoute endedRoute;
    Port endedPort;
    endedRoute.enable(true);
    endedRoute.tick(evo::monoMs(), endedPort);
    table(endedRoute, {1});
    endedRoute.tick(evo::monoMs(), endedPort);
    evo::AudioPlayer endedPlayer;
    assert(endedPlayer.startRouted(endedRoute, "test", "prompt", argv[1]));
    evo::AudioPlayer::stream(8, 4, 0, true, &endedPlayer);
    submitAudio(endedPlayer, 8, 4, voice, sizeof(voice));
    waitRequest(endedRoute, endedPort, 2);
    endedPlayer.endSession();
    table(endedRoute, {1});
    endedRoute.tick(evo::monoMs(), endedPort);
    assert(endedPort.messages.back().function == 0xC03);  // no build after the session ended
    endedPlayer.stop();
    endedRoute.finish(endedPort);

    evo::AudioRoute delayedRoute;
    Port delayedPort;
    delayedRoute.enable(true);
    delayedRoute.tick(evo::monoMs(), delayedPort);
    table(delayedRoute, {1});
    delayedRoute.tick(evo::monoMs(), delayedPort);
    evo::AudioPlayer delayed;
    assert(delayed.startRouted(delayedRoute, "test", "prompt", argv[1]));
    evo::AudioPlayer::stream(9, 5, 0, true, &delayed);
    std::vector<uint8_t> buffered(12000 * 4, 0);
    uint64_t marker = 0;
    for (unsigned i = 0; i < 200 && !marker; ++i) {
        marker = evo::AudioPlayer::data(9, 5, buffered.data(), buffered.size(), &delayed);
        if (!marker) {
            usleep(10000);
        }
    }
    assert(marker == 12000);
    waitRequest(delayedRoute, delayedPort, 2);
    assert(evo::AudioPlayer::progress(9, &delayed) == 0);  // no grant, no playout
    table(delayedRoute, {1});
    delayedRoute.tick(evo::monoMs(), delayedPort);
    assert(delayedPort.messages.back().function == 0x53);
    answer(delayedRoute, delayedPort.messages.back());
    delayedRoute.tick(evo::monoMs(), delayedPort);
    stuck(1);
    table(delayedRoute, {0x315});
    delayedRoute.tick(evo::monoMs(), delayedPort);
    uint64_t progress = 0;
    for (unsigned i = 0; i < 200 && progress < 2400; ++i) {
        progress = evo::AudioPlayer::progress(9, &delayed);
        if (progress < 2400) {
            usleep(10000);
        }
    }
    assert(progress >= 2400 && progress <= marker);  // trim to 200 ms counts as discarded progress
    for (unsigned i = 0; i < 400 && !delayed.failure(); ++i) {
        usleep(10000);
    }
    assert(delayed.failure() == -ETIMEDOUT);
    delayed.stop();
    stuck(0);
    delayedRoute.tick(evo::monoMs() + 1200, delayedPort);
    table(delayedRoute, {0x315});
    delayedRoute.tick(evo::monoMs() + 1201, delayedPort);
    assert(delayedPort.messages.back().function == 0x54);
    answer(delayedRoute, delayedPort.messages.back());
    delayedRoute.tick(evo::monoMs() + 1202, delayedPort);
    table(delayedRoute, {});
    delayedRoute.tick(evo::monoMs() + 1203, delayedPort);
    assert(delayedPort.messages.back().function == 0x53);
    answer(delayedRoute, delayedPort.messages.back());
    delayedRoute.tick(evo::monoMs() + 1204, delayedPort);
    delayedRoute.finish(delayedPort);
    dlclose(lib);
    puts("PASS routed audio: FM prompt, call interruption, media and playback failure");
    return 0;
}
