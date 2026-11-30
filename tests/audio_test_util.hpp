// Copyright (c) 2026 mbalous
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef ENTRY_AAD_TESTS_AUDIO_TEST_UTIL_HPP
#define ENTRY_AAD_TESTS_AUDIO_TEST_UTIL_HPP

#include <assert.h>
#include <unistd.h>

#include "audio_player.hpp"

inline uint64_t submitAudio(evo::AudioPlayer& player, uint8_t channel, uint32_t session, const uint8_t* pcm,
                            size_t bytes) {
    uint64_t marker = 0;
    for (unsigned i = 0; i < 200 && !marker; ++i) {
        marker = evo::AudioPlayer::data(channel, session, pcm, bytes, 0, &player);
        if (!marker) {
            usleep(10000);
        }
    }
    assert(marker);
    return marker;
}

#endif
