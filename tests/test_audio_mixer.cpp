// Copyright (c) 2026 mbalous
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <assert.h>
#include <stdio.h>

#include <vector>

#include "audio_mixer.hpp"

int main() {
    evo::AudioMixer mixer;
    int16_t out[16] = {};
    const uint8_t music[] = {0xe8, 0x03, 0x18, 0xfc, 0xe8, 0x03, 0x18, 0xfc,
                             0xe8, 0x03, 0x18, 0xfc, 0xe8, 0x03, 0x18, 0xfc};
    const uint8_t speech[] = {0xe8, 0x03};
    assert(mixer.pushMedia(music, sizeof(music)));
    assert(mixer.pushSpeech(speech, sizeof(speech), 0));
    assert(mixer.readSpeech(out, 8) == 3);
    for (size_t i = 0; i < 3; ++i) {
        assert(out[i] == 1000);
    }
    assert(mixer.readSpeech(out, 8) == 0 && mixer.mediaFrames() == 4);
    assert(mixer.readMedia(out, 8) == 4 && out[6] == 1000 && out[7] == -1000);
    assert(!mixer.pushMedia(music, 3) && !mixer.pushSpeech(speech, 1, 0) && !mixer.pushSpeech(speech, 2, 2));
    const uint8_t loud[] = {0xff, 0x7f, 0x00, 0x80};
    const uint8_t loudTone[] = {0xff, 0x7f};
    assert(mixer.pushMedia(loud, sizeof(loud)) && mixer.pushSystem(loudTone, sizeof(loudTone)));
    assert(mixer.readMedia(out, 1) == 1 && out[0] == 32767 && out[1] == 22937);
    mixer.clearSystem();
    assert(mixer.pushMedia(music, sizeof(music)));
    mixer.clearMedia();
    assert(mixer.readMedia(out, 1) == 0);
    std::vector<uint8_t> overflow((evo::AudioMixer::kCapacityFrames + 1) * 4, 0);
    overflow[0] = 1;
    overflow[overflow.size() - 4] = 2;
    assert(mixer.pushMedia(overflow.data(), overflow.size()));
    assert(mixer.readMedia(out, 1) == 1 && out[0] == 0);
    std::vector<int16_t> rest(evo::AudioMixer::kCapacityFrames * 2);
    assert(mixer.readMedia(rest.data(), evo::AudioMixer::kCapacityFrames) == evo::AudioMixer::kCapacityFrames - 1);
    assert(rest[(evo::AudioMixer::kCapacityFrames - 2) * 2] == 2);
    assert(mixer.pushMedia(music, sizeof(music)));
    assert(mixer.trimMedia(2) == 2 && mixer.mediaFrames() == 2 && mixer.trimMedia(2) == 0);
    assert(mixer.pushSystem(speech, sizeof(speech)));
    assert(mixer.readMedia(out, 3) == 3);
    assert(out[0] == 1300 && out[1] == 700);
    assert(out[4] == 1000 && out[5] == 1000);
    mixer.clearSystem();
    assert(mixer.readMedia(out, 1) == 0);
    puts("PASS audio mixer: bounds, mono guidance, system ducking, clipping and stream clear");
    return 0;
}
