// Copyright (c) 2026 mbalous
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

#include <vector>

#include "audio_player.hpp"
#include "audio_test_util.hpp"

int main(int argc, char** argv) {
    assert(argc == 2);
    evo::AudioPlayer accounting;
    const uint8_t small[] = {1, 0, 2, 0, 3, 0, 4, 0};
    evo::AudioPlayer::stream(9, 1, 0, true, &accounting);
    assert(evo::AudioPlayer::data(9, 1, small, sizeof(small), 0, &accounting) == 2);
    assert(evo::AudioPlayer::progress(9, &accounting) == 0);
    std::vector<uint8_t> large((evo::AudioMixer::kCapacityFrames + 1) * 4, 0);
    const uint64_t last = evo::AudioPlayer::data(9, 1, large.data(), large.size(), 0, &accounting);
    assert(last == evo::AudioMixer::kCapacityFrames + 3);
    assert(evo::AudioPlayer::progress(9, &accounting) == 3);  // overflow discards oldest and oversized prefix
    accounting.setCall(true);
    assert(evo::AudioPlayer::progress(9, &accounting) == last);
    assert(evo::AudioPlayer::data(9, 1, small, sizeof(small), 0, &accounting) == 0);
    accounting.setCall(false);
    evo::AudioPlayer::stream(8, 2, 0, true, &accounting);
    assert(evo::AudioPlayer::data(8, 2, small, 2, 0, &accounting) == 3);
    evo::AudioPlayer::stream(8, 2, 0, false, &accounting);
    assert(evo::AudioPlayer::progress(8, &accounting) == 0);  // short prompts survive STOP
    evo::AudioPlayer::stream(8, 3, 1, true, &accounting);
    assert(evo::AudioPlayer::progress(8, &accounting) == 3);
    assert(evo::AudioPlayer::data(8, 2, small, 2, 0, &accounting) == 0);
    assert(evo::AudioPlayer::data(8, 3, small, 2, 0, &accounting) == 4);
    accounting.endSession();
    assert(evo::AudioPlayer::progress(8, &accounting) == 4);
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    assert(lib);
    typedef void (*SetError)(int);
    typedef int (*GetValue)();
    SetError setError = nullptr, setStuck = nullptr;
    GetValue written = nullptr, closed = nullptr;
    *reinterpret_cast<void**>(&setError) = dlsym(lib, "fake_audio_error");
    *reinterpret_cast<void**>(&written) = dlsym(lib, "fake_audio_written");
    *reinterpret_cast<void**>(&closed) = dlsym(lib, "fake_audio_closed");
    *reinterpret_cast<void**>(&setStuck) = dlsym(lib, "fake_audio_stuck");
    assert(setError && setStuck && written && closed);
    evo::AudioPlayer player;
    assert(!player.start("missing", argv[1]));
    assert(player.start("test", argv[1]));
    const uint8_t pcm[] = {1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0};
    evo::AudioPlayer::stream(9, 7, 0, true, &player);
    uint64_t played = 0;
    for (unsigned i = 0; i < 200 && !played; ++i) {
        played = evo::AudioPlayer::data(9, 7, pcm, sizeof(pcm), 0, &player);
        if (!played) {
            usleep(10000);
        }
    }
    assert(played == 3);
    for (unsigned i = 0; i < 200 && written() < 3; ++i) {
        usleep(10000);
    }
    assert(written() == 3 && player.failure() == 0);
    uint64_t progress = 0;
    for (unsigned i = 0; i < 200 && progress < played; ++i) {
        progress = evo::AudioPlayer::progress(9, &player);
        if (progress < played) {
            usleep(10000);
        }
    }
    assert(progress >= played);
    evo::AudioPlayer::stream(9, 7, 0, false, &player);
    setError(-EIO);
    evo::AudioPlayer::stream(9, 8, 0, true, &player);
    submitAudio(player, 9, 8, pcm, sizeof(pcm));
    for (unsigned i = 0; i < 200 && !player.failure(); ++i) {
        usleep(10000);
    }
    assert(player.failure() == -EIO);
    player.stop();
    assert(closed() == 1);
    assert(player.start("test", argv[1]));
    setStuck(1);
    evo::AudioPlayer::stream(9, 9, 0, true, &player);
    submitAudio(player, 9, 9, pcm, sizeof(pcm));
    for (unsigned i = 0; i < 400 && !player.failure(); ++i) {
        usleep(10000);
    }
    assert(player.failure() == -ETIMEDOUT);
    setStuck(0);
    player.stop();
    assert(closed() == 2);
    dlclose(lib);
    puts("PASS audio player: bounded worker, partial writes, stream lifecycle and error reporting");
    return 0;
}
