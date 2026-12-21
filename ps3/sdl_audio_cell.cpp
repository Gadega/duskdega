// The SDL3 audio-stream calls Dusklight's audio system makes, implemented on the PS3's cellAudio.
//
// One 2-channel float port runs at 48 kHz. A feeder thread wakes on each cellAudio heartbeat,
// asks the stream callback (Dusklight's DSP mixer) for audio until a block is queued, and writes
// that block a few blocks ahead of the hardware read position, as PS3 games feed their ports.

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_init.h>
#include <cell/audio.h>
#include <sys/event_queue.h>

// Frame profiler (ps3/reference_gx.c); 5 is PS3_PERF_MIX.
extern "C" unsigned long long ps3_perf_now(void);
extern "C" void ps3_perf_add(int phase, unsigned long long start);
extern "C" volatile int ps3_opt_mixer; // lab A/B: 0 plays silence instead of running the mixer

namespace {
constexpr int Channels = 2;
constexpr int BlockFrames = CELL_AUDIO_BLOCK_SAMPLES;  // 256
constexpr int BlockFloats = BlockFrames * Channels;
}  // namespace

struct SDL_AudioStream {
    SDL_AudioStreamCallback callback = nullptr;
    void* userdata = nullptr;
    int channels = Channels;
    std::mutex mutex;
    std::vector<float> queued;  // Interleaved samples put by the callback, not yet played.
    std::atomic<bool> paused{true};
    std::atomic<bool> running{false};
    std::thread feeder;
    uint32_t port = 0;
    sys_event_queue_t queue = 0;
    sys_ipc_key_t key = 0;
};

namespace {
bool audioInitialized = false;
// The open stream, for ps3_audio_shutdown on the way out to the XMB.
std::atomic<SDL_AudioStream*> openStream{nullptr};

void feed(SDL_AudioStream* stream) {
    CellAudioPortConfig config{};
    if (cellAudioGetPortConfig(stream->port, &config) != CELL_OK) {
        std::puts("Dusklight PS3: could not read the audio port configuration");
        return;
    }
    volatile uint64_t* readIndex = reinterpret_cast<volatile uint64_t*>(static_cast<uintptr_t>(config.readIndexAddr));
    float* ring = reinterpret_cast<float*>(static_cast<uintptr_t>(config.portAddr));
    const uint32_t blocks = static_cast<uint32_t>(config.nBlock);
    const uint32_t lookahead = blocks / 2;
    float block[BlockFloats];

    while (stream->running.load(std::memory_order_acquire)) {
        sys_event_t event;
        if (sysEventQueueReceive(stream->queue, &event, 100 * 1000) != 0) {
            continue;
        }
        bool haveBlock = false;
        if (!stream->paused.load(std::memory_order_acquire) && stream->callback && ps3_opt_mixer) {
            for (int attempts = 0; attempts < 8; ++attempts) {
                {
                    std::lock_guard lock(stream->mutex);
                    if (stream->queued.size() >= static_cast<size_t>(BlockFloats)) {
                        std::memcpy(block, stream->queued.data(), sizeof(block));
                        stream->queued.erase(stream->queued.begin(), stream->queued.begin() + BlockFloats);
                        haveBlock = true;
                        break;
                    }
                }
                const int needed = static_cast<int>(sizeof(block));
                const auto mixStart = ps3_perf_now();
                stream->callback(stream->userdata, stream, needed, needed);
                ps3_perf_add(5 /* PS3_PERF_MIX */, mixStart);
            }
        }
        if (!haveBlock) {
            std::memset(block, 0, sizeof(block));
        }
        const uint32_t writeIndex = static_cast<uint32_t>((*readIndex + lookahead) % blocks);
        std::memcpy(&ring[writeIndex * BlockFloats], block, sizeof(block));
    }
}
}  // namespace

extern "C" {
bool SDL_Init(SDL_InitFlags flags) {
    if ((flags & SDL_INIT_AUDIO) && !audioInitialized) {
        const int rc = cellAudioInit();
        audioInitialized = rc == CELL_OK || rc == static_cast<int>(CELL_AUDIO_ERROR_ALREADY_INIT);
        if (!audioInitialized) {
            std::printf("Dusklight PS3: cellAudioInit failed (0x%08x)\n", static_cast<unsigned>(rc));
            return false;
        }
    }
    return true;
}

void SDL_QuitSubSystem(SDL_InitFlags flags) {
    if ((flags & SDL_INIT_AUDIO) && audioInitialized) {
        cellAudioQuit();
        audioInitialized = false;
    }
}

SDL_AudioStream* SDL_OpenAudioDeviceStream(SDL_AudioDeviceID, const SDL_AudioSpec* spec,
                                           SDL_AudioStreamCallback callback, void* userdata) {
    if (!audioInitialized && !SDL_Init(SDL_INIT_AUDIO)) {
        return nullptr;
    }
    if (!spec || spec->format != SDL_AUDIO_F32 || spec->freq != 48000) {
        std::puts("Dusklight PS3: unsupported audio stream format");
        return nullptr;
    }
    if (spec->channels != Channels) {
        std::printf("Dusklight PS3: %d-channel output is not supported; the PS3 port is stereo\n",
                    spec->channels);
        return nullptr;
    }
    auto* stream = new SDL_AudioStream;
    stream->callback = callback;
    stream->userdata = userdata;

    CellAudioPortParam param{};
    param.nChannel = CELL_AUDIO_PORT_2CH;
    param.nBlock = CELL_AUDIO_BLOCK_16;
    param.attr = CELL_AUDIO_PORTATTR_INITLEVEL;
    param.level = 1.0f;
    if (cellAudioPortOpen(&param, &stream->port) != CELL_OK ||
        cellAudioCreateNotifyEventQueue(&stream->queue, &stream->key) != CELL_OK ||
        cellAudioSetNotifyEventQueue(stream->key) != CELL_OK)
    {
        std::puts("Dusklight PS3: could not open the cellAudio port");
        delete stream;
        return nullptr;
    }
    CellAudioPortConfig config{};
    cellAudioGetPortConfig(stream->port, &config);
    std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(config.portAddr)), 0, config.portSize);
    cellAudioPortStart(stream->port);
    stream->running.store(true, std::memory_order_release);
    stream->feeder = std::thread(feed, stream);
    openStream.store(stream, std::memory_order_release);
    std::puts("Dusklight PS3: audio output started (cellAudio, 48 kHz stereo)");
    return stream;
}

bool SDL_PutAudioStreamData(SDL_AudioStream* stream, const void* buffer, int length) {
    if (!stream || !buffer || length <= 0) {
        return false;
    }
    const auto* samples = static_cast<const float*>(buffer);
    std::lock_guard lock(stream->mutex);
    stream->queued.insert(stream->queued.end(), samples, samples + length / static_cast<int>(sizeof(float)));
    return true;
}

bool SDL_PauseAudioStreamDevice(SDL_AudioStream* stream) {
    if (stream) {
        stream->paused.store(true, std::memory_order_release);
    }
    return stream != nullptr;
}

bool SDL_ResumeAudioStreamDevice(SDL_AudioStream* stream) {
    if (stream) {
        stream->paused.store(false, std::memory_order_release);
    }
    return stream != nullptr;
}

void SDL_DestroyAudioStream(SDL_AudioStream* stream) {
    if (!stream) {
        return;
    }
    SDL_AudioStream* expected = stream;
    openStream.compare_exchange_strong(expected, nullptr);
    stream->running.store(false, std::memory_order_release);
    if (stream->feeder.joinable()) {
        stream->feeder.join();
    }
    cellAudioPortStop(stream->port);
    cellAudioRemoveNotifyEventQueue(stream->key);
    sysEventQueueDestroy(stream->queue, 0);
    cellAudioPortClose(stream->port);
    delete stream;
}

// Stops the feeder thread, closes the port and shuts cellAudio down before the process exits.
void ps3_audio_shutdown(void) {
    if (auto* stream = openStream.exchange(nullptr)) {
        SDL_DestroyAudioStream(stream);
    }
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}
}
