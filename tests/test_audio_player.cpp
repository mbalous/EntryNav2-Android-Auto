// Copyright (c) 2026 mbalous
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <assert.h>
#include <stdio.h>

#include <vector>

#include "audio_player.hpp"

int main() {
    evo::AudioPlayer accounting;
    const uint8_t small[] = {1, 0, 2, 0, 3, 0, 4, 0};
    evo::AudioPlayer::stream(9, 1, 0, true, &accounting);
    assert(evo::AudioPlayer::data(9, 1, small, sizeof(small), &accounting) == 2);
    assert(evo::AudioPlayer::progress(9, &accounting) == 0);
    std::vector<uint8_t> large((evo::AudioMixer::kCapacityFrames + 1) * 4, 0);
    const uint64_t last = evo::AudioPlayer::data(9, 1, large.data(), large.size(), &accounting);
    assert(last == evo::AudioMixer::kCapacityFrames + 3);
    assert(evo::AudioPlayer::progress(9, &accounting) == 3);  // overflow discards oldest and oversized prefix
    accounting.setCall(true);
    assert(evo::AudioPlayer::progress(9, &accounting) == last);
    assert(evo::AudioPlayer::data(9, 1, small, sizeof(small), &accounting) == 0);
    accounting.setCall(false);
    evo::AudioPlayer::stream(8, 2, 0, true, &accounting);
    assert(evo::AudioPlayer::data(8, 2, small, 2, &accounting) == 3);
    evo::AudioPlayer::stream(8, 2, 0, false, &accounting);
    assert(evo::AudioPlayer::progress(8, &accounting) == 0);  // short prompts survive STOP
    evo::AudioPlayer::stream(8, 3, 1, true, &accounting);
    assert(evo::AudioPlayer::progress(8, &accounting) == 3);
    assert(evo::AudioPlayer::data(8, 2, small, 2, &accounting) == 0);
    assert(evo::AudioPlayer::data(8, 3, small, 2, &accounting) == 4);
    accounting.endSession();
    assert(evo::AudioPlayer::progress(8, &accounting) == 4);
    puts("PASS audio player: queue progress, overflow and stream lifecycle");
    return 0;
}
