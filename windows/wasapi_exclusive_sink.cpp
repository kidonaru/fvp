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
#include <bit>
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

struct MaskList {
    std::array<DWORD, 4> values{};
    size_t count = 0;

    void add(DWORD mask) {
        for (size_t i = 0; i < count; ++i)
            if (values[i] == mask) return;
        if (count < values.size()) values[count++] = mask;
    }
};

DWORD defaultMask(int channels) {
    switch (channels) {
    case 1: return KSAUDIO_SPEAKER_MONO;
    case 2: return KSAUDIO_SPEAKER_STEREO;
    case 4: return KSAUDIO_SPEAKER_QUAD;
    case 6: return KSAUDIO_SPEAKER_5POINT1_SURROUND;
    case 8: return KSAUDIO_SPEAKER_7POINT1_SURROUND;
    default: return 0;
    }
}

MaskList masksFor(int channels, DWORD rawMask) {
    MaskList list;
    if (rawMask && std::popcount(rawMask) == channels)
        list.add(rawMask);
    switch (channels) {
    case 1:
        list.add(KSAUDIO_SPEAKER_MONO);
        break;
    case 2:
        list.add(KSAUDIO_SPEAKER_STEREO);
        break;
    case 4:
        list.add(KSAUDIO_SPEAKER_QUAD);
        list.add(KSAUDIO_SPEAKER_SURROUND);
        break;
    case 6:
        list.add(KSAUDIO_SPEAKER_5POINT1_SURROUND);
        list.add(KSAUDIO_SPEAKER_5POINT1);
        break;
    case 8:
        list.add(KSAUDIO_SPEAKER_7POINT1_SURROUND);
        list.add(KSAUDIO_SPEAKER_7POINT1);
        break;
    default:
        break;
    }
    if (list.count == 0) list.add(0);
    return list;
}

struct DownmixMatrix {
    static constexpr int kMaxChannels = 32;
    std::array<double, kMaxChannels> left{};
    std::array<double, kMaxChannels> right{};

    static DownmixMatrix build(int channels, DWORD rawMask) {
        DownmixMatrix m;
        constexpr double kSqrtHalf = 0.70710678118654752440;
        const DWORD mask = (rawMask && std::popcount(rawMask) == channels)
            ? rawMask : defaultMask(channels);
        if (mask && std::popcount(mask) == channels) {
            int idx = 0;
            for (int bit = 0; bit < 32 && idx < channels; ++bit) {
                const DWORD spk = 1u << bit;
                if (!(mask & spk)) continue;
                switch (spk) {
                case SPEAKER_FRONT_LEFT:
                    m.left[idx] = 1.0;
                    break;
                case SPEAKER_FRONT_RIGHT:
                    m.right[idx] = 1.0;
                    break;
                case SPEAKER_FRONT_CENTER:
                case SPEAKER_TOP_CENTER:
                case SPEAKER_TOP_FRONT_CENTER:
                case SPEAKER_TOP_BACK_CENTER:
                    m.left[idx] = kSqrtHalf;
                    m.right[idx] = kSqrtHalf;
                    break;
                case SPEAKER_LOW_FREQUENCY:
                    // ITU-R BS.775 / FFmpeg 既定に従い LFE はステレオダウンミックスに含めない
                    break;
                case SPEAKER_BACK_LEFT:
                case SPEAKER_SIDE_LEFT:
                case SPEAKER_FRONT_LEFT_OF_CENTER:
                case SPEAKER_TOP_FRONT_LEFT:
                case SPEAKER_TOP_BACK_LEFT:
                    m.left[idx] = kSqrtHalf;
                    break;
                case SPEAKER_BACK_RIGHT:
                case SPEAKER_SIDE_RIGHT:
                case SPEAKER_FRONT_RIGHT_OF_CENTER:
                case SPEAKER_TOP_FRONT_RIGHT:
                case SPEAKER_TOP_BACK_RIGHT:
                    m.right[idx] = kSqrtHalf;
                    break;
                case SPEAKER_BACK_CENTER:
                default:
                    m.left[idx] = 0.5;
                    m.right[idx] = 0.5;
                    break;
                }
                ++idx;
            }
        } else {
            if (channels > 0) m.left[0] = 1.0;
            if (channels > 1) m.right[1] = 1.0;
            for (int c = 2; c < channels && c < kMaxChannels; ++c) {
                m.left[c] = kSqrtHalf;
                m.right[c] = kSqrtHalf;
            }
        }
        double sumL = 0.0;
        double sumR = 0.0;
        for (int c = 0; c < channels && c < kMaxChannels; ++c) {
            sumL += m.left[c];
            sumR += m.right[c];
        }
        const double norm = std::max({1.0, sumL, sumR});
        for (int c = 0; c < channels && c < kMaxChannels; ++c) {
            m.left[c] /= norm;
            m.right[c] /= norm;
        }
        return m;
    }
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

void writeSample(BYTE* dest, Format out, double value) {
    value = std::clamp(value, -1.0, 1.0);
    if (out.type == SampleFormat::F32) {
        const float sample = static_cast<float>(value);
        memcpy(dest, &sample, sizeof(sample));
    } else if (out.type == SampleFormat::S16) {
        const auto sample = static_cast<int16_t>(std::min(32767.0, std::round(value * 32768.0)));
        memcpy(dest, &sample, sizeof(sample));
    } else {
        const int step = out.validBits == 24 ? 256 : 1;
        const auto sample = static_cast<int32_t>(std::min(2147483648.0 - step,
            std::round(value * (2147483648.0 / step)) * step));
        memcpy(dest, &sample, sizeof(sample));
    }
}

template<class T>
double readNormalized(T sample) {
    double value = static_cast<double>(sample);
    if constexpr (std::is_integral_v<T>)
        value /= sizeof(T) == 2 ? 32768.0 : 2147483648.0;
    return value;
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
            writeSample(dest, out, readNormalized(src[i * stride]) * gain);
        }
    }
}

template<class T>
void downmixPack(const AudioFrame& frame, UINT32 offset, UINT32 count, BYTE* dst,
                 Format out, float gain, bool planar, const DownmixMatrix& matrix) {
    const int srcChannels = frame.channels();
    const auto bytes = out.type == SampleFormat::S16 ? 2 : 4;
    const T* planes[DownmixMatrix::kMaxChannels]{};
    const int stride = planar ? 1 : srcChannels;
    for (int c = 0; c < srcChannels; ++c) {
        planes[c] = reinterpret_cast<const T*>(frame.bufferData(planar ? c : 0))
            + offset * stride + (planar ? 0 : c);
    }
    for (UINT32 i = 0; i < count; ++i) {
        double l = 0.0;
        double r = 0.0;
        const size_t idx = static_cast<size_t>(i) * stride;
        for (int c = 0; c < srcChannels; ++c) {
            const double s = readNormalized(planes[c][idx]);
            l += s * matrix.left[c];
            r += s * matrix.right[c];
        }
        auto* dest = dst + i * 2 * bytes;
        writeSample(dest, out, l * gain);
        writeSample(dest + bytes, out, r * gain);
    }
}

HRESULT convert(const AudioFrame& frame, UINT32 offset, UINT32 count,
                BYTE* dst, Format out, float gain, const DownmixMatrix* downmix = nullptr) {
    const auto type = frame.format();
    switch (type) {
    case SampleFormat::S16:
    case SampleFormat::S16P:
        if (downmix)
            downmixPack<int16_t>(frame, offset, count, dst, out, gain, type == SampleFormat::S16P, *downmix);
        else
            pack<int16_t>(frame, offset, count, dst, out, gain, type == SampleFormat::S16P);
        break;
    case SampleFormat::S32:
    case SampleFormat::S32P:
        if (downmix)
            downmixPack<int32_t>(frame, offset, count, dst, out, gain, type == SampleFormat::S32P, *downmix);
        else
            pack<int32_t>(frame, offset, count, dst, out, gain, type == SampleFormat::S32P);
        break;
    case SampleFormat::F32:
    case SampleFormat::F32P:
        if (downmix)
            downmixPack<float>(frame, offset, count, dst, out, gain, type == SampleFormat::F32P, *downmix);
        else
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
    int sourceChannels = 0;
    DWORD sourceMask = 0;
    bool downmixing = false;
    DownmixMatrix downmix{};
    Format format{};
    WORD block = 0;

    ~Endpoint() {
        close();
    }

    void close() {
        if (client) client->Stop();
        clock.Reset();
        render.Reset();
        client.Reset();
        if (ready.handle) ResetEvent(ready.handle);
        frequency = 0;
        periodFrames = 0;
        rate = 0;
        channels = 0;
        sourceChannels = 0;
        sourceMask = 0;
        downmixing = false;
        downmix = {};
        format = {};
        block = 0;
    }

    bool matches(const AudioFrame& frame) const {
        return frame.sampleRate() == rate &&
            frame.channels() == sourceChannels &&
            static_cast<DWORD>(frame.channelMask()) == sourceMask;
    }

    HRESULT tryOpen(IMMDevice* device, REFERENCE_TIME basePeriod,
                    int targetChannels, DWORD rawMask, SampleFormat inputFormat) {
        auto activate = [&] {
            client.Reset();
            return device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(client.GetAddressOf()));
        };
        const auto masks = masksFor(targetChannels, rawMask);
        const auto fmts = candidates(inputFormat);
        for (size_t mi = 0; mi < masks.count; ++mi) {
            for (auto candidate : fmts) {
                if (!client) {
                    const HRESULT hr = activate();
                    if (FAILED(hr)) return hr;
                }
                auto w = candidate.wave(rate, targetChannels, masks.values[mi]);
                HRESULT hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.Format, nullptr);
                if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT || hr == S_FALSE) continue;
                if (FAILED(hr)) return hr;
                REFERENCE_TIME period = basePeriod;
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
                if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) {
                    client.Reset();
                    continue;
                }
                if (FAILED(hr)) return hr;
                channels = targetChannels;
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
        }
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    HRESULT open(const AudioFrame& first) {
        close();
        rate = first.sampleRate();
        sourceChannels = first.channels();
        sourceMask = static_cast<DWORD>(first.channelMask());
        if (rate <= 0 || sourceChannels < 1 || sourceChannels > DownmixMatrix::kMaxChannels)
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                      CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        if (FAILED(hr)) return hr;
        ComPtr<IMMDevice> device;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr)) return hr;

        // 曲送りやトラック切替で排他セッションを閉じた直後は、audiosrv の非同期解放により
        // 一時的に AUDCLNT_E_DEVICE_IN_USE が返ることがあるため短時間だけ再試行する
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (attempt > 0) Sleep(25);
            client.Reset();
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(client.GetAddressOf()));
            if (FAILED(hr)) break;
            REFERENCE_TIME basePeriod = 0;
            hr = client->GetDevicePeriod(&basePeriod, nullptr);
            if (FAILED(hr)) break;

            // 元のチャンネル数のままネイティブ排他出力を試す
            hr = tryOpen(device.Get(), basePeriod, sourceChannels, sourceMask, first.format());
            if (SUCCEEDED(hr)) return hr;

            // 2ch 専用デバイスなどで多チャンネル非対応の場合のみ、元のサンプルレートを維持してステレオダウンミックスする
            if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT && sourceChannels > 2) {
                client.Reset();
                hr = tryOpen(device.Get(), basePeriod, 2, KSAUDIO_SPEAKER_STEREO, first.format());
                if (SUCCEEDED(hr)) {
                    downmixing = true;
                    downmix = DownmixMatrix::build(sourceChannels, sourceMask);
                    return hr;
                }
            }
            if (hr != AUDCLNT_E_DEVICE_IN_USE) break;
        }
        close();
        return hr;
    }
};
}

struct WasapiExclusiveSink::Impl {
    enum class State { Idle, Active, Paused, Draining, Failed, Stopped };
    static constexpr size_t kQueueCapacity = 256;
    static constexpr double kPtsDiscontinuitySec = 0.25;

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
    bool seeking = false;
    int activeSeeks = 0;
    bool hasExpectedPts = false;
    double expectedNextPts = 0;
    std::array<AudioFrame, kQueueCapacity> queue;
    size_t head = 0;
    size_t size = 0;
    size_t queuedSamples = 0;
    UINT32 offset = 0;

    using Time = std::chrono::steady_clock;
    double position = 0;
    Time::time_point anchor = Time::now();

    bool done() const {
        return state == State::Failed || state == State::Stopped;
    }

    double now() const {
        if (state == State::Idle && !seeking)
            return position + std::chrono::duration<double>(Time::now() - anchor).count();
        return position;
    }

    bool isDiscontinuity(const AudioFrame& frame) const {
        const double ts = frame.timestamp();
        return hasExpectedPts && ts >= 0 && std::abs(ts - expectedNextPts) > kPtsDiscontinuitySec;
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
        queuedSamples = 0;
        offset = 0;
        hasExpectedPts = false;
        wake();
    }

    int push(const AudioFrame& frame) {
        if (!frame) return 0;
        std::unique_lock lock(mutex);
        // シーク完了前に流れてくる旧位置のフレームは破棄し、時計の逆戻りと映像同期破綻を防ぐ
        if (seeking) return 0;
        const auto ticket = generation;
        if (frame.timestamp() == mdk::TimestampEOS) {
            if (done() || state == State::Paused || state == State::Idle) return 0;
            state = State::Draining;
            SetEvent(changed.handle);
            space.wait(lock, [&] { return ticket != generation || state != State::Draining; });
            return 0;
        }
        const auto samples = frame.samplesPerChannel();
        if (samples <= 0) return 0;
        // TrueHD などの小フレーム(40サンプル)でも約 200ms 分を確保しつつ、大フレームでの過剰バッファを防ぐ
        const size_t maxSamples = static_cast<size_t>(std::max(4096, frame.sampleRate() / 5));
        space.wait(lock, [&] {
            return done() || seeking || ticket != generation || state == State::Paused ||
                (size < queue.size() && (size < 4 || queuedSamples < maxSamples));
        });
        if (done() || seeking || ticket != generation || size == queue.size()) return 0;
        if (state == State::Idle) state = State::Active;
        if (state == State::Paused) resume = State::Active;
        queue[(head + size++) % queue.size()] = frame;
        queuedSamples += static_cast<size_t>(samples);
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
            if (!device.matches(frame)) break;
            const auto samples = static_cast<UINT32>(frame.samplesPerChannel());
            if (offset == 0) {
                if (isDiscontinuity(frame)) break;
                const double ts = frame.timestamp();
                if (ts >= 0) {
                    expectedNextPts = ts + static_cast<double>(samples) / static_cast<double>(device.rate);
                    hasExpectedPts = true;
                }
            }
            const auto count = std::min(samples - offset, device.periodFrames - written);
            hr = convert(frame, offset, count, buffer + written * device.block,
                         device.format, volume.load(),
                         device.downmixing ? &device.downmix : nullptr);
            if (FAILED(hr)) break;
            offset += count;
            written += count;
            queuedSamples = queuedSamples > count ? queuedSamples - count : 0;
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
                    hasExpectedPts = false;
                    ready = false;
                }
            }
            if (state != State::Paused && !running && (size || submitted)) {
                if (device.client && size && !device.matches(queue[head])) {
                    device.close();
                    submitted = lastSample = 0;
                    hasExpectedPts = false;
                    ready = false;
                }
                if (!device.client) {
                    if (!size) {
                        submitted = lastSample = 0;
                        continue;
                    }
                    const auto first = queue[head];
                    lock.unlock();
                    const auto hr = device.open(first);
                    if (FAILED(hr)) return hr;
                    continue;
                }
                if (!submitted) {
                    origin = position = queue[head].timestamp();
                    hasExpectedPts = false;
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
                if (size && !device.matches(queue[head])) {
                    // 音声トラック切替等でチャンネル数やサンプルレートが変わったらエンドポイントを開き直す
                    device.close();
                    running = false;
                    submitted = lastSample = 0;
                    hasExpectedPts = false;
                    continue;
                }
                if (size && offset == 0 && isDiscontinuity(queue[head])) {
                    // シーク・ループ等で PTS が不連続に飛んだら時計を新フレーム基準へ合わせ直す
                    hr = device.client->Stop();
                    if (FAILED(hr)) return hr;
                    hr = device.client->Reset();
                    if (FAILED(hr)) return hr;
                    ResetEvent(device.ready.handle);
                    running = false;
                    submitted = lastSample = 0;
                    hasExpectedPts = false;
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

uint64_t WasapiExclusiveSink::beginSeek(int64_t positionMs) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->done()) return 0;
    ++impl_->activeSeeks;
    impl_->seeking = true;
    impl_->clear();
    impl_->position = static_cast<double>(positionMs) / 1000.0;
    impl_->anchor = Impl::Time::now();
    if (impl_->state == Impl::State::Paused) impl_->resume = Impl::State::Idle;
    else impl_->state = Impl::State::Idle;
    return static_cast<uint64_t>(impl_->activeSeeks);
}

void WasapiExclusiveSink::onMediaStatus(mdk::MediaStatus oldValue, mdk::MediaStatus newValue) {
    if (!mdk::flags_removed(oldValue, newValue, mdk::MediaStatus::Seeking)) return;
    std::lock_guard lock(impl_->mutex);
    if (impl_->done() || !impl_->seeking || impl_->activeSeeks > 1) return;
    impl_->seeking = false;
    impl_->anchor = Impl::Time::now();
}

void WasapiExclusiveSink::completeSeek(uint64_t, int64_t) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->done()) return;
    if (impl_->activeSeeks > 0) --impl_->activeSeeks;
    if (impl_->activeSeeks == 0 && impl_->seeking) {
        impl_->seeking = false;
        impl_->anchor = Impl::Time::now();
    }
}

void WasapiExclusiveSink::stop() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->activeSeeks = 0;
        impl_->seeking = false;
        impl_->state = Impl::State::Stopped;
        impl_->clear();
    }
    if (impl_->worker.joinable()) impl_->worker.join();
}
