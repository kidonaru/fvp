#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "wasapi_exclusive_sink.h"

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace {
using Microsoft::WRL::ComPtr;
using mdk::AudioFrame;
using mdk::SampleFormat;

struct Event {
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~Event() { if (handle) CloseHandle(handle); }
};

struct Format {
    SampleFormat type;
    WORD validBits;

    WAVEFORMATEXTENSIBLE wave(int rate, int channels, DWORD mask) const {
        WAVEFORMATEXTENSIBLE w{};
        auto& f = w.Format;
        f.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        f.nChannels = static_cast<WORD>(channels);
        f.nSamplesPerSec = rate;
        f.wBitsPerSample = type == SampleFormat::S16 ? 16 : 32;
        f.nBlockAlign = static_cast<WORD>(channels * f.wBitsPerSample / 8);
        f.nAvgBytesPerSec = rate * f.nBlockAlign;
        f.cbSize = sizeof(w) - sizeof(f);
        w.Samples.wValidBitsPerSample = validBits;
        w.dwChannelMask = mask;
        w.SubFormat = type == SampleFormat::F32
            ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
        return w;
    }
};

std::array<Format, 4> candidates(SampleFormat input) {
    constexpr Format s16{SampleFormat::S16, 16};
    constexpr Format s32{SampleFormat::S32, 32};
    constexpr Format s24{SampleFormat::S32, 24};
    constexpr Format f32{SampleFormat::F32, 32};
    switch (input) {
    case SampleFormat::S16:
    case SampleFormat::S16P:
        return {s16, s32, s24, f32};
    case SampleFormat::F32:
    case SampleFormat::F32P:
        return {f32, s32, s24, s16};
    default:
        return {s32, s24, s16, f32};
    }
}

template<class T>
void pack(const AudioFrame& frame, UINT32 offset, UINT32 count, BYTE* dst,
          Format out, float gain, bool planar) {
    const int channels = frame.channels();
    const auto bytes = out.type == SampleFormat::S16 ? 2 : 4;
    const bool exact = gain == 1.0f && out.validBits == 8 * sizeof(T) &&
        (out.type == SampleFormat::F32) == std::is_floating_point_v<T>;
    if (exact && !planar) {
        memcpy(dst, frame.bufferData() + offset * channels * sizeof(T),
               count * channels * sizeof(T));
        return;
    }
    for (int c = 0; c < channels; ++c) {
        const auto* src = reinterpret_cast<const T*>(frame.bufferData(planar ? c : 0));
        const int stride = planar ? 1 : channels;
        src += offset * stride + (planar ? 0 : c);
        for (UINT32 i = 0; i < count; ++i) {
            auto* dest = dst + (i * channels + c) * bytes;
            if (exact) {
                memcpy(dest, src + i * stride, sizeof(T));
                continue;
            }
            double value = src[i * stride];
            if constexpr (std::is_integral_v<T>)
                value /= sizeof(T) == 2 ? 32768.0 : 2147483648.0;
            value = std::clamp(value * gain, -1.0, 1.0);
            if (out.type == SampleFormat::F32) {
                const float sample = static_cast<float>(value);
                memcpy(dest, &sample, sizeof(sample));
            } else if (out.type == SampleFormat::S16) {
                const auto sample = static_cast<int16_t>(std::min(32767.0, std::round(value * 32768)));
                memcpy(dest, &sample, sizeof(sample));
            } else {
                const int step = out.validBits == 24 ? 256 : 1;
                const auto sample = static_cast<int32_t>(std::min(2147483648.0 - step,
                    std::round(value * (2147483648.0 / step)) * step));
                memcpy(dest, &sample, sizeof(sample));
            }
        }
    }
}

HRESULT convert(const AudioFrame& frame, UINT32 offset, UINT32 count,
                BYTE* dst, Format out, float gain) {
    const auto type = frame.format();
    switch (type) {
    case SampleFormat::S16:
    case SampleFormat::S16P:
        pack<int16_t>(frame, offset, count, dst, out, gain, type == SampleFormat::S16P);
        break;
    case SampleFormat::S32:
    case SampleFormat::S32P:
        pack<int32_t>(frame, offset, count, dst, out, gain, type == SampleFormat::S32P);
        break;
    case SampleFormat::F32:
    case SampleFormat::F32P:
        pack<float>(frame, offset, count, dst, out, gain, type == SampleFormat::F32P);
        break;
    default:
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    return S_OK;
}

struct Endpoint {
    Event ready;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    ComPtr<IAudioClock> clock;
    UINT64 frequency = 0;
    UINT32 periodFrames = 0;
    int rate = 0;
    int channels = 0;
    Format format{};
    WORD block = 0;

    ~Endpoint() {
        if (client) client->Stop();
    }

    HRESULT open(const AudioFrame& first) {
        rate = first.sampleRate();
        channels = first.channels();
        if (rate <= 0 || channels < 1 || channels > 32)
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        DWORD mask = static_cast<DWORD>(first.channelMask());
        if (!mask && channels == 2) mask = KSAUDIO_SPEAKER_STEREO;
        if (!mask && channels == 1) mask = KSAUDIO_SPEAKER_MONO;
        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                      CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        if (FAILED(hr)) return hr;
        ComPtr<IMMDevice> device;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr)) return hr;
        auto activate = [&] {
            client.Reset();
            return device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(client.GetAddressOf()));
        };
        hr = activate();
        if (FAILED(hr)) return hr;
        REFERENCE_TIME period = 0;
        hr = client->GetDevicePeriod(&period, nullptr);
        if (FAILED(hr)) return hr;
        for (auto candidate : candidates(first.format())) {
            auto w = candidate.wave(rate, channels, mask);
            hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.Format, nullptr);
            if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT || hr == S_FALSE) continue;
            if (FAILED(hr)) return hr;
            auto initialize = [&] {
                return client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &w.Format, nullptr);
            };
            hr = initialize();
            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                hr = client->GetBufferSize(&periodFrames);
                if (FAILED(hr)) return hr;
                period = (10000000LL * periodFrames + rate / 2) / rate;
                hr = activate();
                if (FAILED(hr)) return hr;
                hr = initialize();
            }
            if (FAILED(hr)) return hr;
            format = candidate;
            block = w.Format.nBlockAlign;
            hr = client->GetBufferSize(&periodFrames);
            if (FAILED(hr)) return hr;
            hr = client->SetEventHandle(ready.handle);
            if (FAILED(hr)) return hr;
            hr = client->GetService(IID_PPV_ARGS(&render));
            if (FAILED(hr)) return hr;
            hr = client->GetService(IID_PPV_ARGS(&clock));
            if (FAILED(hr)) return hr;
            return clock->GetFrequency(&frequency);
        }
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
};
}

struct WasapiExclusiveSink::Impl {
    enum class State { Idle, Active, Paused, Draining, Failed, Stopped };

    explicit Impl(Failure fn) : failure(std::move(fn)) {}

    Failure failure;
    std::atomic<float> volume{1.0f};
    std::thread worker;
    Event changed;
    std::mutex mutex;
    std::condition_variable space;
    State state = State::Paused;
    State resume = State::Idle;
    uint64_t generation = 0;
    std::array<AudioFrame, 16> queue;
    size_t head = 0;
    size_t size = 0;
    UINT32 offset = 0;

    using Time = std::chrono::steady_clock;
    double position = 0;
    Time::time_point anchor = Time::now();

    bool done() const {
        return state == State::Failed || state == State::Stopped;
    }

    double now() const {
        if (state == State::Idle)
            return position + std::chrono::duration<double>(Time::now() - anchor).count();
        return position;
    }

    void wake() {
        SetEvent(changed.handle);
        space.notify_all();
    }

    void clear() {
        ++generation;
        while (size) {
            queue[head] = AudioFrame{};
            head = (head + 1) % queue.size();
            --size;
        }
        offset = 0;
        wake();
    }

    int push(const AudioFrame& frame) {
        if (!frame) return 0;
        std::unique_lock lock(mutex);
        const auto ticket = generation;
        if (frame.timestamp() == mdk::TimestampEOS) {
            if (done() || state == State::Paused || state == State::Idle) return 0;
            state = State::Draining;
            SetEvent(changed.handle);
            space.wait(lock, [&] { return ticket != generation || state != State::Draining; });
            return 0;
        }
        if (frame.samplesPerChannel() <= 0) return 0;
        space.wait(lock, [&] {
            return done() || ticket != generation || state == State::Paused || size < queue.size();
        });
        if (done() || ticket != generation || size == queue.size()) return 0;
        if (state == State::Idle) state = State::Active;
        if (state == State::Paused) resume = State::Active;
        queue[(head + size++) % queue.size()] = frame;
        if (size == 1) SetEvent(changed.handle);
        return 0;
    }

    HRESULT fill(Endpoint& device, UINT32& written) {
        BYTE* buffer = nullptr;
        HRESULT hr = device.render->GetBuffer(device.periodFrames, &buffer);
        if (FAILED(hr)) return hr;
        written = 0;
        while (size && written < device.periodFrames) {
            const auto& frame = queue[head];
            if (frame.channels() != device.channels || frame.sampleRate() != device.rate) {
                hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
                break;
            }
            const auto samples = static_cast<UINT32>(frame.samplesPerChannel());
            const auto count = std::min(samples - offset, device.periodFrames - written);
            hr = convert(frame, offset, count, buffer + written * device.block,
                         device.format, volume.load());
            if (FAILED(hr)) break;
            offset += count;
            written += count;
            if (offset == samples) {
                queue[head] = AudioFrame{};
                head = (head + 1) % queue.size();
                --size;
                offset = 0;
                space.notify_all();
            }
        }
        memset(buffer + written * device.block, 0, (device.periodFrames - written) * device.block);
        const auto released = device.render->ReleaseBuffer(device.periodFrames, 0);
        return FAILED(hr) ? hr : released;
    }

    HRESULT play() {
        Endpoint device;
        HANDLE events[]{changed.handle, device.ready.handle};
        uint64_t current = 0;
        UINT64 submitted = 0;
        UINT64 lastSample = 0;
        double origin = 0;
        bool running = false;
        bool ready = false;
        for (;;) {
            std::unique_lock lock(mutex);
            if (done()) return S_OK;
            if (current != generation || state == State::Paused) {
                if (running) {
                    const auto hr = device.client->Stop();
                    if (FAILED(hr)) return hr;
                    running = false;
                }
                if (current != generation) {
                    if (device.client) {
                        const auto hr = device.client->Reset();
                        if (FAILED(hr)) return hr;
                        ResetEvent(device.ready.handle);
                    }
                    current = generation;
                    submitted = lastSample = 0;
                    ready = false;
                }
            }
            if (state != State::Paused && !running && (size || submitted)) {
                if (!device.client) {
                    const auto first = queue[head];
                    lock.unlock();
                    const auto hr = device.open(first);
                    if (FAILED(hr)) return hr;
                    continue;
                }
                if (!submitted) {
                    origin = position = queue[head].timestamp();
                    UINT32 written;
                    const auto hr = fill(device, written);
                    if (FAILED(hr)) return hr;
                    submitted = device.periodFrames;
                    lastSample = written;
                }
                const auto hr = device.client->Start();
                if (FAILED(hr)) return hr;
                running = true;
            }
            if (running && ready) {
                ready = false;
                UINT64 ticks;
                HRESULT hr = device.clock->GetPosition(&ticks, nullptr);
                if (FAILED(hr)) return hr;
                const double elapsed = static_cast<double>(ticks) / static_cast<double>(device.frequency);
                position = origin + elapsed;
                if (state == State::Draining && !size &&
                    elapsed * device.rate >= static_cast<double>(lastSample)) {
                    state = State::Idle;
                    anchor = Time::now();
                    clear();
                    continue;
                }
                UINT32 written;
                hr = fill(device, written);
                if (FAILED(hr)) return hr;
                if (written) lastSample = submitted + written;
                submitted += device.periodFrames;
            }
            lock.unlock();
            const auto result = WaitForMultipleObjects(running ? 2 : 1, events, FALSE,
                                                       running ? 2000 : INFINITE);
            if (result == WAIT_TIMEOUT) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            if (result == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
            ready = result == WAIT_OBJECT_0 + 1;
        }
    }

    void run() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            DWORD index = 0;
            const auto task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &index);
            hr = play();
            if (task) AvRevertMmThreadCharacteristics(task);
            CoUninitialize();
        }
        if (FAILED(hr)) {
            {
                std::lock_guard lock(mutex);
                if (done()) return;
                state = State::Failed;
                clear();
            }
            const char* reason = "排他出力を開始または継続できません";
            if (hr == AUDCLNT_E_DEVICE_IN_USE) reason = "出力デバイスは使用中です";
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) reason = "出力デバイスが切断されました";
            if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) reason = "元の音声形式に対応していません";
            if (hr == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED) reason = "排他モードが許可されていません";
            failure(static_cast<int>(hr), reason);
        }
    }
};

WasapiExclusiveSink::WasapiExclusiveSink(Failure failure)
    : impl_(std::make_unique<Impl>(std::move(failure))) {}

WasapiExclusiveSink::~WasapiExclusiveSink() {
    stop();
}

void WasapiExclusiveSink::attach(mdk::Player& player) {
    player.setAudioBackends({"null"});
    player.onFrame<AudioFrame>([this](AudioFrame& frame, int) {
        return impl_->push(frame);
    });
    player.onSync([this] { return position(); });
    impl_->worker = std::thread([this] { impl_->run(); });
}

void WasapiExclusiveSink::detach(mdk::Player& player) {
    stop();
    player.onFrame<AudioFrame>(nullptr);
    player.onSync(nullptr);
}

void WasapiExclusiveSink::setVolume(float volume) {
    impl_->volume.store(std::clamp(volume, 0.0f, 1.0f));
}

double WasapiExclusiveSink::position() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->now();
}

void WasapiExclusiveSink::pause(bool paused) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->done() || (impl_->state == Impl::State::Paused) == paused) return;
    impl_->position = impl_->now();
    impl_->anchor = Impl::Time::now();
    if (paused) impl_->resume = impl_->state;
    impl_->state = paused ? Impl::State::Paused : impl_->resume;
    impl_->wake();
}

void WasapiExclusiveSink::seek(int64_t positionMs) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->done()) return;
    impl_->clear();
    impl_->position = static_cast<double>(positionMs) / 1000.0;
    impl_->anchor = Impl::Time::now();
    if (impl_->state == Impl::State::Paused) impl_->resume = Impl::State::Idle;
    else impl_->state = Impl::State::Idle;
}

void WasapiExclusiveSink::stop() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->state = Impl::State::Stopped;
        impl_->clear();
    }
    if (impl_->worker.joinable()) impl_->worker.join();
}
