#include "../windows/wasapi_exclusive_sink.cpp"

#include <cassert>
#include <cstdio>

using namespace std::chrono_literals;

static void checkPcm() {
    const int16_t data[] = {-32768, 32767, 1000, -1000};
    AudioFrame pcm(SampleFormat::S16, 2, 44100, 2);
    const uint8_t* source[] = {reinterpret_cast<const uint8_t*>(data)};
    pcm.setBuffers(source, sizeof(data));
    const auto formats = candidates(pcm.format());
    auto wave = formats[0].wave(44100, 2, KSAUDIO_SPEAKER_STEREO);
    assert(wave.Format.nSamplesPerSec == 44100 && wave.Format.wBitsPerSample == 16);
    int16_t dst[4]{};
    assert(convert(pcm, 0, 2, reinterpret_cast<BYTE*>(dst), formats[0], 1) == S_OK);
    assert(memcmp(data, dst, sizeof(dst)) == 0);
    assert(convert(pcm, 0, 2, reinterpret_cast<BYTE*>(dst), formats[0], 0.5f) == S_OK);
    assert(dst[0] == -16384 && dst[1] == 16384 && dst[2] == 500 && dst[3] == -500);

    const float left[] = {-1, 0.25f};
    const float right[] = {1, 0.5f};
    AudioFrame planar(SampleFormat::F32P, 2, 48000, 2);
    const uint8_t* planes[] = {reinterpret_cast<const uint8_t*>(left),
                               reinterpret_cast<const uint8_t*>(right)};
    planar.setBuffers(planes, sizeof(left));
    float result[4]{};
    assert(convert(planar, 0, 2, reinterpret_cast<BYTE*>(result),
                   candidates(planar.format())[0], 1) == S_OK);
    assert(result[0] == -1 && result[1] == 1 && result[2] == 0.25f && result[3] == 0.5f);
    int32_t s24[4]{};
    assert(convert(planar, 0, 2, reinterpret_cast<BYTE*>(s24),
                   {SampleFormat::S32, 24}, 1) == S_OK);
    assert(s24[0] == INT32_MIN && s24[1] == 0x7fffff00 && s24[2] == 0x20000000);
    puts("PCM OK");
}

static bool checkPlayback(const char* path) {
    mdk::Player player;
    std::atomic<int> error{0};
    WasapiExclusiveSink sink([&](int hr, const char* detail) {
        fprintf(stderr, "%08x %s\n", static_cast<unsigned>(hr), detail);
        error = hr;
    });
    sink.attach(player);
    sink.setVolume(0.05f);
    player.setMedia(path);
    if (strstr(path, ".flac")) player.setActiveTracks(mdk::MediaType::Video, {});
    sink.pause(false);
    player.set(mdk::State::Playing);
    std::this_thread::sleep_for(1200ms);
    const auto before = sink.position();
    const bool audioOnly = strstr(path, ".flac") != nullptr;
    AudioFrame probe(audioOnly ? SampleFormat::S16 : SampleFormat::F32P,
                     2, audioOnly ? 44100 : 48000, 64);
    HRESULT busy;
    {
        Endpoint second;
        busy = second.open(probe);
    }
    sink.pause(true);
    player.set(mdk::State::Paused);
    player.waitFor(mdk::State::Paused, 1000);
    const auto paused = sink.position();
    std::this_thread::sleep_for(250ms);
    const auto held = sink.position();
    sink.setVolume(0.025f);
    sink.seek(3000);
    player.seek(3000);
    sink.pause(false);
    player.set(mdk::State::Playing);
    std::this_thread::sleep_for(900ms);
    const auto after = sink.position();
    sink.stop();
    player.set(mdk::State::Stopped);
    const bool stopped = player.waitFor(mdk::State::Stopped, 1000);
    sink.detach(player);
    Endpoint next;
    const auto reopened = next.open(probe);
    printf("再生中の再取得 %08x 停止後 %08x\n",
           static_cast<unsigned>(busy), static_cast<unsigned>(reopened));
    printf("%s 再生 %.3f 一時停止 %.3f → %.3f シーク後 %.3f 停止 %d\n",
           path, before, paused, held, after, stopped);
    return !error && busy == AUDCLNT_E_DEVICE_IN_USE && SUCCEEDED(reopened) &&
           before > 0 && paused == held && after >= 3 && after < 4.5 && stopped;
}

int main(int argc, char** argv) {
    checkPcm();
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
    bool ok = true;
    for (int i = 1; i < argc; ++i)
        if (!checkPlayback(argv[i])) ok = false;
    CoUninitialize();
    return ok ? 0 : 1;
}
