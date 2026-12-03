// macOS/Linux port of audio_out.cpp: the output through an SDL3 audio stream
// on the default device instead of WASAPI. As there, the stream is float at
// the device's own rate and the resampling is AudioStream's; SDL follows the
// system's default output by itself (headphones plugged in, etc.), and the
// thread reopens the stream when the speaker layout changes or it fails.
#include "audio_out.h"

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdio>
#include <vector>

namespace {

// What SDL's audio thread needs while the stream is open
struct Feed {
    AudioOut* out;
    AudioStream* stream;
    int channels, rate;
    std::atomic<int>* speakers;
    std::atomic<AudioOut::Extra>* extra;
    std::atomic<void*>* extra_user;
    std::atomic<bool> layout_changed{false};
    std::vector<float> buf;
};

// SDL asks for `additional` bytes more: pulled from the queue, plus the menus' music
void SDLCALL feed(void* user, SDL_AudioStream* s, int additional, int) {
    auto* f = static_cast<Feed*>(user);
    if (additional <= 0) return;
    size_t frames = size_t(additional) / (sizeof(float) * size_t(f->channels));
    if (!frames) frames = 1;
    f->buf.resize(frames * size_t(f->channels));
    auto mode = AudioStream::Speakers(f->speakers->load());
    if (AudioStream::channels(mode) != f->channels) {   // another layout: silence until reopened
        f->layout_changed = true;
        std::fill(f->buf.begin(), f->buf.end(), 0.0f);
    } else {
        f->stream->pull(f->buf.data(), frames, mode);
        if (AudioOut::Extra extra = f->extra->load()) extra(f->extra_user->load(), f->buf.data(), frames, f->channels, f->rate);
    }
    SDL_PutAudioStreamData(s, f->buf.data(), int(f->buf.size() * sizeof(float)));
}

}  // namespace

bool AudioOut::start() {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        fprintf(stderr, "[audio] SDL audio: %s\n", SDL_GetError());
        return false;
    }
    running_ = true;
    thread_ = std::thread([this] { run(); });
    return true;
}

void AudioOut::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void AudioOut::run() {
    bool warned = false;
    while (running_) {
        bool opened = play_default_device();
        if (!opened && !warned) {
            fprintf(stderr, "[audio] could not open the audio output (%s); retrying in the background\n", SDL_GetError());
            warned = true;
        }
        // Layout changed: open again now. None available: try again every half second
        for (int i = 0; i < (opened ? 1 : 10) && running_; i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// Plays until the layout changes, the device fails or the output stops.
// Returns false if the device could not be opened at all.
bool AudioOut::play_default_device() {
    const auto mode = AudioStream::Speakers(speakers_.load());
    const int channels = AudioStream::channels(mode);   // 4: front L, R, back L, R (SDL's quad order)
    SDL_AudioSpec dev{};
    int dev_frames = 0;
    int rate = SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, &dev_frames) && dev.freq > 0 ? dev.freq : 48000;
    Feed f{this, &stream_, channels, rate, &speakers_, &extra_, &extra_user_};
    stream_.set_output_rate(rate);
    SDL_AudioSpec spec{SDL_AUDIO_F32, channels, rate};
    SDL_AudioStream* s = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, &f);
    if (!s) return false;
    SDL_ResumeAudioStreamDevice(s);
    printf("[audio] output at %d Hz, %d channels (the device has %d)\n", rate, channels, dev.channels);
    while (running_ && !f.layout_changed) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (SDL_AudioDevicePaused(SDL_GetAudioStreamDevice(s)) && !SDL_ResumeAudioStreamDevice(s)) break;   // lost
    }
    SDL_DestroyAudioStream(s);   // (stops the callbacks before `f` goes)
    return true;
}
