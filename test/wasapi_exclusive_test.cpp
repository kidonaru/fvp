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

    // 5.1 / 7.1 のマスク候補と ITU-R BS.775 ダウンミックス係数を検証する
    const auto masks51 = masksFor(6, KSAUDIO_SPEAKER_5POINT1_SURROUND);
    assert(masks51.count == 2 &&
           masks51.values[0] == KSAUDIO_SPEAKER_5POINT1_SURROUND &&
           masks51.values[1] == KSAUDIO_SPEAKER_5POINT1);
    const auto masks51Default = masksFor(6, 0);
    assert(masks51Default.count == 2 &&
           masks51Default.values[0] == KSAUDIO_SPEAKER_5POINT1_SURROUND &&
           masks51Default.values[1] == KSAUDIO_SPEAKER_5POINT1);
    const auto masks71 = masksFor(8, 0);
    assert(masks71.count == 2 &&
           masks71.values[0] == KSAUDIO_SPEAKER_7POINT1_SURROUND &&
           masks71.values[1] == KSAUDIO_SPEAKER_7POINT1);

    const auto dm51 = DownmixMatrix::build(6, KSAUDIO_SPEAKER_5POINT1_SURROUND);
    assert(dm51.left[0] > 0.41 && dm51.right[0] == 0.0); // FL
    assert(dm51.left[1] == 0.0 && dm51.right[1] > 0.41); // FR
    assert(std::abs(dm51.left[2] - dm51.right[2]) < 1e-9 && dm51.left[2] > 0.29); // FC
    assert(dm51.left[3] == 0.0 && dm51.right[3] == 0.0); // LFE 除外
    assert(dm51.left[4] > 0.29 && dm51.right[4] == 0.0); // SL
    assert(dm51.left[5] == 0.0 && dm51.right[5] > 0.29); // SR

    // 5.1ch F32P → 2ch F32 ダウンミックス（全チャンネル 1.0 でクリップせず正規化 1.0 になる）
    const float ch0[] = {1.0f, 1.0f};
    const float ch1[] = {1.0f, 0.0f};
    const float ch2[] = {1.0f, 0.0f};
    const float ch3[] = {1.0f, 1.0f}; // LFE
    const float ch4[] = {1.0f, 0.0f};
    const float ch5[] = {1.0f, 0.0f};
    AudioFrame surround(SampleFormat::F32P, 6, 48000, 2);
    const uint8_t* spl[] = {
        reinterpret_cast<const uint8_t*>(ch0),
        reinterpret_cast<const uint8_t*>(ch1),
        reinterpret_cast<const uint8_t*>(ch2),
        reinterpret_cast<const uint8_t*>(ch3),
        reinterpret_cast<const uint8_t*>(ch4),
        reinterpret_cast<const uint8_t*>(ch5),
    };
    surround.setBuffers(spl, sizeof(ch0));
    float stereoOut[4]{};
    assert(convert(surround, 0, 2, reinterpret_cast<BYTE*>(stereoOut),
                   {SampleFormat::F32, 32}, 1.0f, &dm51) == S_OK);
    assert(std::abs(stereoOut[0] - 1.0f) < 1e-5f && std::abs(stereoOut[1] - 1.0f) < 1e-5f);
    assert(std::abs(stereoOut[2] - static_cast<float>(dm51.left[0])) < 1e-5f && stereoOut[3] == 0.0f);
    assert(convert(surround, 0, 2, reinterpret_cast<BYTE*>(stereoOut),
                   {SampleFormat::F32, 32}, 0.5f, &dm51) == S_OK);
    assert(std::abs(stereoOut[0] - 0.5f) < 1e-5f && std::abs(stereoOut[1] - 0.5f) < 1e-5f);
    // シーク中は旧フレームを破棄し、多重シーク時は最後の完了までゲートを閉じ続けることを検証する
    {
        WasapiExclusiveSink gated([](int, const char*) {});
        const auto s1 = gated.beginSeek(10000);
        const auto s2 = gated.beginSeek(20000);
        assert(gated.position() == 20.0);
        // 先行シークの Seeking 解除通知ではまだ解除されない
        gated.onMediaStatus(mdk::MediaStatus::Seeking, mdk::MediaStatus::Loaded);
        assert(gated.position() == 20.0);
        gated.completeSeek(s1, -2);
        // 残り 1 件になってからの Seeking 解除でゲートが開く
        gated.onMediaStatus(mdk::MediaStatus::Seeking, mdk::MediaStatus::Loaded);
        gated.completeSeek(s2, 20000);
        // 終端後の再 prepare 相当で pause(true) + seek(pos) を呼ぶと時計が巻き戻り停止保持される
        gated.pause(true);
        gated.seek(5000);
        assert(gated.position() == 5.0);
        std::this_thread::sleep_for(50ms);
        assert(gated.position() == 5.0);
    }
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
    const auto s1 = sink.beginSeek(3000);
    player.onMediaStatus([&](mdk::MediaStatus o, mdk::MediaStatus n) {
        sink.onMediaStatus(o, n);
        return true;
    });
    player.seek(3000, mdk::SeekFlag::FromStart, [&](int64_t r) { sink.completeSeek(s1, r); });
    sink.pause(false);
    player.set(mdk::State::Playing);
    std::this_thread::sleep_for(900ms);
    const auto after = sink.position();
    // 再生中の前方・後方シークで時計が追従することを確認する
    const auto s2 = sink.beginSeek(1000);
    player.seek(1000, mdk::SeekFlag::FromStart, [&](int64_t r) { sink.completeSeek(s2, r); });
    std::this_thread::sleep_for(700ms);
    const auto back = sink.position();
    sink.stop();
    player.set(mdk::State::Stopped);
    const bool stopped = player.waitFor(mdk::State::Stopped, 1000);
    sink.detach(player);
    Endpoint next;
    const auto reopened = next.open(probe);
    printf("再生中の再取得 %08x 停止後 %08x\n",
           static_cast<unsigned>(busy), static_cast<unsigned>(reopened));
    printf("%s 再生 %.3f 一時停止 %.3f → %.3f シーク後 %.3f 後方シーク %.3f 停止 %d\n",
           path, before, paused, held, after, back, stopped);
    return !error && busy == AUDCLNT_E_DEVICE_IN_USE && SUCCEEDED(reopened) &&
           before > 0 && paused == held && after >= 3 && after < 4.5 &&
           back >= 1 && back < 2.5 && stopped;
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
