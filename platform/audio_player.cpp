// Copyright (c) 2026 mbalous
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "audio_player.hpp"

#include <errno.h>
#include <unistd.h>

#include "aa_protocol.hpp"
#include "audio_route.hpp"
#include "evo_log.hpp"

namespace evo {
namespace {
const uint32_t kPlaybackTimeoutMs = 2000;
}  // namespace

AudioPlayer::AudioPlayer()
    : route_(nullptr),
      thread_(0),
      started_(false),
      quit_(false),
      inCall_(false),
      promptOpen_(false),
      generation_{},
      failure_(0) {
    for (unsigned i = 0; i < 3; ++i) {
        active_[i] = seen_[i] = false;
        sessions_[i] = configs_[i] = lastData_[i] = 0;
        submitted_[i] = released_[i] = 0;
    }
    pthread_mutex_init(&mu_, nullptr);
    pthread_cond_init(&cv_, nullptr);
}

AudioPlayer::~AudioPlayer() {
    stop();
    pthread_cond_destroy(&cv_);
    pthread_mutex_destroy(&mu_);
}

bool AudioPlayer::start(const char* pcm, const char* library) {
    if (started_) {
        ELOG("AudioPlayer", "already started");
        return false;
    }
    if (!output_.open(pcm, library)) {
        return false;
    }
    pthread_mutex_lock(&mu_);
    route_ = nullptr;
    pthread_mutex_unlock(&mu_);
    return startWorker();
}

bool AudioPlayer::startRouted(AudioRoute& route, const char* mediaPcm, const char* promptPcm, const char* library) {
    if (started_) {
        ELOG("AudioPlayer", "already started");
        return false;
    }
    if (!output_.open(mediaPcm, library)) {
        return false;
    }
    if (!promptPcm || !*promptPcm || !library || !*library) {
        ELOG("AudioPlayer", "missing prompt PCM or ALSA library");
        output_.close();
        return false;
    }
    promptPcm_ = promptPcm;
    library_ = library;
    promptOpen_ = false;
    pthread_mutex_lock(&mu_);
    route_ = &route;
    pthread_mutex_unlock(&mu_);
    return startWorker();
}

bool AudioPlayer::startWorker() {
    quit_ = false;
    failure_.store(0);
    if (pthread_create(&thread_, nullptr, threadMain, this) != 0) {
        ELOG("AudioPlayer", "cannot start playback worker");
        output_.close();
        promptOutput_.close();
        pthread_mutex_lock(&mu_);
        route_ = nullptr;
        pthread_mutex_unlock(&mu_);
        return false;
    }
    started_ = true;
    return true;
}

void AudioPlayer::stop() {
    if (!started_) {
        return;
    }
    pthread_mutex_lock(&mu_);
    quit_ = true;
    pthread_cond_signal(&cv_);
    pthread_mutex_unlock(&mu_);
    pthread_join(thread_, nullptr);
    started_ = false;
    pthread_mutex_lock(&mu_);
    if (route_) {
        route_->request(0);
    }
    route_ = nullptr;
    for (unsigned i = 0; i < 3; ++i) {
        active_[i] = seen_[i] = false;
    }
    for (unsigned i = 0; i < 3; ++i) {
        clear(i);
    }
    pthread_mutex_unlock(&mu_);
    output_.close();
    promptOutput_.close();
    promptOpen_ = false;
}

void AudioPlayer::setCall(bool active) {
    pthread_mutex_lock(&mu_);
    if (inCall_ != active) {
        inCall_ = active;
        for (unsigned i = 0; i < 3; ++i) {
            clear(i);
            seen_[i] = false;
        }
        ++generation_[0];
        ++generation_[1];
        if (active && route_) {
            route_->prohibitRestore();
            route_->request(0);
        }
        pthread_cond_signal(&cv_);
    }
    pthread_mutex_unlock(&mu_);
}

void AudioPlayer::endSession() {
    pthread_mutex_lock(&mu_);
    for (unsigned i = 0; i < 3; ++i) {
        active_[i] = seen_[i] = false;
    }
    for (unsigned i = 0; i < 3; ++i) {
        clear(i);
    }
    ++generation_[0];
    ++generation_[1];
    if (route_) {
        route_->request(0);
    }
    pthread_cond_signal(&cv_);
    pthread_mutex_unlock(&mu_);
}

void AudioPlayer::stream(uint8_t channel, uint32_t session, uint32_t config, bool started, void* user) {
    AudioPlayer* self = static_cast<AudioPlayer*>(user);
    if (!self || !aa::channel::isAudioSink(channel)) {
        ELOG("AudioPlayer", "invalid stream callback");
        return;
    }
    const unsigned index = aa::channel::audioIndex(channel);
    pthread_mutex_lock(&self->mu_);
    self->active_[index] = started;
    self->seen_[index] = false;
    self->sessions_[index] = session;
    self->configs_[index] = config;
    if (started || index == 1) {
        self->clear(index);
        ++self->generation_[self->route_ && index == 0 ? 1 : 0];
    }
    pthread_cond_signal(&self->cv_);
    pthread_mutex_unlock(&self->mu_);
}

uint64_t AudioPlayer::data(uint8_t channel, uint32_t session, const uint8_t* pcm, size_t bytes, uint64_t, void* user) {
    AudioPlayer* self = static_cast<AudioPlayer*>(user);
    if (!self || !aa::channel::isAudioSink(channel)) {
        ELOG("AudioPlayer", "invalid PCM callback");
        return 0;
    }
    const unsigned index = aa::channel::audioIndex(channel);
    if (pthread_mutex_trylock(&self->mu_) != 0) {
        ELOG("AudioPlayer", "PCM dropped while playback buffer is busy");
        return 0;
    }
    if (self->inCall_) {
        pthread_mutex_unlock(&self->mu_);
        return 0;
    }
    uint64_t marker = 0;
    if (self->active_[index] && self->sessions_[index] == session) {
        const size_t before = self->queued(index);
        const bool ok = index == 1   ? self->mixer_.pushMedia(pcm, bytes)
                        : index == 2 ? self->mixer_.pushSystem(pcm, bytes)
                                     : self->mixer_.pushSpeech(pcm, bytes, self->configs_[index]);
        if (ok) {
            const uint64_t frames = index == 1                                 ? bytes / 4
                                    : index == 0 && self->configs_[index] == 1 ? bytes / 2
                                                                               : (bytes / 2) * 3;
            self->submitted_[index] += frames;
            self->released_[index] += before + frames - self->queued(index);
            marker = self->submitted_[index];
            self->lastData_[index] = monoMs();
            self->seen_[index] = true;
            pthread_cond_signal(&self->cv_);
        } else {
            ELOG("AudioPlayer", "invalid PCM for channel %u", channel);
        }
    } else {
        ELOG("AudioPlayer", "PCM for inactive stream on channel %u", channel);
    }
    pthread_mutex_unlock(&self->mu_);
    return marker;
}

uint64_t AudioPlayer::progress(uint8_t channel, void* user) {
    AudioPlayer* self = static_cast<AudioPlayer*>(user);
    if (!self || !aa::channel::isAudioSink(channel)) {
        ELOG("AudioPlayer", "invalid progress callback");
        return 0;
    }
    if (pthread_mutex_trylock(&self->mu_) != 0) {
        return 0;
    }
    const uint64_t progress = self->released_[aa::channel::audioIndex(channel)];
    pthread_mutex_unlock(&self->mu_);
    return progress;
}

size_t AudioPlayer::queued(unsigned index) const {
    return index == 1 ? mixer_.mediaFrames() : index == 2 ? mixer_.systemFrames() : mixer_.speechFrames();
}

void AudioPlayer::clear(unsigned index) {
    released_[index] += queued(index);
    if (index == 1) {
        mixer_.clearMedia();
    } else if (index == 2) {
        mixer_.clearSystem();
    } else {
        mixer_.clearSpeech();
    }
}

void* AudioPlayer::threadMain(void* user) {
    static_cast<AudioPlayer*>(user)->run();
    return nullptr;
}

void AudioPlayer::run() {
    int16_t samples[480 * 2];
    size_t count = 0, offset = 0;
    uint32_t generation[] = {0, 0};
    uint32_t stalledSince = 0;
    uint32_t lastPromptWrite = 0;
    bool stalled = false;
    bool promptPending = false;
    uint16_t selected = 0;
    bool granted = false;
    for (;;) {
        pthread_mutex_lock(&mu_);
        const bool mediaReset = generation[0] != generation_[0];
        const bool promptReset = generation[1] != generation_[1];
        if (mediaReset || promptReset) {
            if (selected == 0x31A ? promptReset : mediaReset) {
                count = offset = 0;
                stalled = false;
            }
            if (promptReset) {
                promptPending = false;
            }
            generation[0] = generation_[0];
            generation[1] = generation_[1];
            const bool quit = quit_;
            pthread_mutex_unlock(&mu_);
            if (quit) {
                break;
            }
            if ((mediaReset && !output_.flush()) || (promptReset && promptOpen_ && !promptOutput_.flush())) {
                failure_.store(-EIO);
                break;
            }
            continue;
        }
        if (route_) {
            const uint32_t now = monoMs();
            uint16_t wanted = 0;
            if (!inCall_) {
                if (mixer_.speechFrames() || (selected == 0x31A && offset < count) ||
                    (active_[0] && seen_[0] && now - lastData_[0] < 300)) {
                    wanted = 0x31A;
                } else if (mixer_.mediaFrames() || mixer_.systemFrames() || (selected == 0x315 && offset < count) ||
                           (active_[1] && seen_[1] && now - lastData_[1] < 1000) ||
                           (active_[2] && seen_[2] && now - lastData_[2] < 300)) {
                    wanted = 0x315;
                }
            }
            if (wanted == 0x31A && !promptOpen_) {
                pthread_mutex_unlock(&mu_);
                if (!promptOutput_.open(promptPcm_.c_str(), library_.c_str(), 1)) {
                    failure_.store(-EIO);
                    break;
                }
                promptOpen_ = true;
                continue;
            }
            if (route_->failure()) {
                failure_.store(-EIO);
                pthread_mutex_unlock(&mu_);
                break;
            }
            if (selected == 0x31A && wanted != selected && promptPending && !inCall_ && !quit_ &&
                route_->owns(selected)) {
                pthread_mutex_unlock(&mu_);
                const long pending = promptOutput_.pendingFrames();
                if (pending < 0 || (pending > 0 && now - lastPromptWrite >= kPlaybackTimeoutMs)) {
                    ELOG("AudioPlayer", "cannot finish prompt playback (pending=%ld)", pending);
                    failure_.store(pending < 0 ? static_cast<int>(pending) : -ETIMEDOUT);
                    break;
                }
                promptPending = pending > 0;
                if (promptPending) {
                    usleep(10000);
                }
                continue;
            }
            route_->request(wanted);
            if (selected != wanted) {
                selected = wanted;
                granted = false;
                count = offset = 0;
                stalled = false;
                promptPending = false;
                pthread_mutex_unlock(&mu_);
                if (!output_.flush() || (promptOpen_ && !promptOutput_.flush())) {
                    failure_.store(-EIO);
                    break;
                }
                continue;
            }
            if (!wanted || !route_->owns(wanted)) {
                timespec until;
                clock_gettime(CLOCK_REALTIME, &until);
                until.tv_nsec += 20000000;
                if (until.tv_nsec >= 1000000000) {
                    ++until.tv_sec;
                    until.tv_nsec -= 1000000000;
                }
                if (!quit_) {
                    pthread_cond_timedwait(&cv_, &mu_, &until);
                }
                const bool quit = quit_;
                pthread_mutex_unlock(&mu_);
                if (quit) {
                    break;
                }
                continue;
            }
            if (!granted) {
                granted = true;
                if (wanted == 0x315) {
                    const size_t dropped = mixer_.trimMedia(9600);  // 200 ms at 48 kHz
                    released_[1] += dropped;
                    if (dropped) {
                        ELOG("AudioPlayer", "trimmed %u stale media frames after route grant",
                             static_cast<unsigned>(dropped));
                    }
                }
            }
        }
        while (!quit_ && offset == count) {
            const size_t before[] = {queued(0), queued(1), queued(2)};
            count = mixer_.read(samples, 480, !route_ || selected == 0x315, !route_ || selected == 0x31A,
                                !route_ || selected == 0x315);
            for (unsigned i = 0; i < 3; ++i) {
                released_[i] += before[i] - queued(i);
            }
            offset = 0;
            if (count) {
                if (route_ && selected == 0x31A) {
                    for (size_t i = 0; i < count; ++i) {
                        samples[i] = samples[i * 2];
                    }
                }
                break;
            }
            stalled = false;
            if (route_) {
                break;
            }
            pthread_cond_wait(&cv_, &mu_);
            if (generation[0] != generation_[0]) {
                break;
            }
        }
        const bool quit = quit_;
        pthread_mutex_unlock(&mu_);
        if (quit) {
            break;
        }
        if (offset == count) {
            usleep(10000);
            continue;
        }
        const bool prompt = route_ && selected == 0x31A;
        const long written = prompt ? promptOutput_.write(samples + offset, count - offset)
                                    : output_.write(samples + offset * 2, count - offset);
        if (written > 0) {
            offset += static_cast<size_t>(written);
            stalled = false;
            if (prompt) {
                promptPending = true;
                lastPromptWrite = monoMs();
            }
        } else if (written == 0 || written == -EAGAIN) {
            const uint32_t now = monoMs();
            if (!stalled) {
                stalled = true;
                stalledSince = now;
            } else if (now - stalledSince >= kPlaybackTimeoutMs) {
                failure_.store(-ETIMEDOUT);
                ELOG("AudioPlayer", "playback stalled for 2 seconds");
                break;
            }
            usleep(10000);
        } else {
            failure_.store(static_cast<int>(written));
            ELOG("AudioPlayer", "playback stopped: error %ld", written);
            break;
        }
    }
    if (route_) {
        route_->request(0);
    }
}

}  // namespace evo
