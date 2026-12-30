#pragma once

#include <mdk/Player.h>
#include <functional>
#include <memory>

class WasapiExclusiveSink {
public:
    using Failure = std::function<void(int, const char*)>;

    explicit WasapiExclusiveSink(Failure failure);
    ~WasapiExclusiveSink();
    void attach(mdk::Player& player);
    void detach(mdk::Player& player);
    void setVolume(float volume);
    double position() const;
    void pause(bool paused);
    void seek(int64_t positionMs);
    uint64_t beginSeek(int64_t positionMs);
    void onMediaStatus(mdk::MediaStatus oldValue, mdk::MediaStatus newValue);
    void completeSeek(uint64_t serial, int64_t resultMs);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
