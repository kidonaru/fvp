// Copyright 2022-2026 Wang Bin. All rights reserved.
// AI participated
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "mdk/Player.h"
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <iostream>
#include <thread>
#ifdef _WIN32
#include "../../windows/wasapi_exclusive_sink.h"
#include <windows.h>
#endif
#include "dart_api_types.h"
#include "callbacks.h"
#if __has_include("version.h")
#include "version.h"
#endif

using namespace std;

// Dart_CObject の文字列は UTF-8 が必要。Windows の MDK ログが ACP の場合だけ変換する。
static string normalizeLogMessage(const char* logMsg)
{
    if (!logMsg)
        return {};
#ifndef _WIN32
    return logMsg;
#else
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, logMsg, -1, nullptr, 0) > 0)
        return logMsg;

    const auto wideSize = MultiByteToWideChar(CP_ACP, 0, logMsg, -1, nullptr, 0);
    if (wideSize <= 0)
        return logMsg;
    wstring wide(wideSize, L'\0');
    if (MultiByteToWideChar(CP_ACP, 0, logMsg, -1, wide.data(), wideSize) <= 0)
        return logMsg;

    const auto utf8Size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8Size <= 0)
        return logMsg;
    string utf8(utf8Size, '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, wide.data(), -1, utf8.data(), utf8Size, nullptr, nullptr) <= 0)
        return logMsg;
    utf8.pop_back();
    return utf8;
#endif
}

class Player final: public mdk::Player
{
public:
    struct CallbackState {
        mutex mtx;
        condition_variable cv;
        bool closing = false;
        int active = 0;
    };

    class CallbackGuard final {
    public:
        CallbackGuard(const weak_ptr<Player>& wp, const shared_ptr<CallbackState>& state)
            : state_(state)
        {
            {
                const scoped_lock lock(state_->mtx);
                if (state_->closing)
                    return;
                ++state_->active;
                active_ = true;
            }
            player_ = wp.lock();
            if (!player_)
                finish();
        }

        CallbackGuard(const CallbackGuard&) = delete;
        CallbackGuard& operator=(const CallbackGuard&) = delete;

        ~CallbackGuard() { finish(); }

        explicit operator bool() const { return bool(player_); }
        Player* get() const { return player_.get(); }

    private:
        void finish() {
            if (!active_)
                return;
            player_.reset(); // release the wrapper before shutdown observes zero active callbacks
            const scoped_lock lock(state_->mtx);
            if (--state_->active == 0)
                state_->cv.notify_all();
            active_ = false;
        }

        shared_ptr<CallbackState> state_;
        shared_ptr<Player> player_;
        bool active_ = false;
    };

    Player(int64_t handle)
        : mdk::Player(reinterpret_cast<mdkPlayerAPI*>(handle))
    {
    }

    void stopCallbacks() {
        const auto state = callbackState;
        // Close admission before draining so no new callback can retain this non-owning Player wrapper.
        {
            const scoped_lock lock(state->mtx);
            state->closing = true;
        }
        for (auto& value : reply)
            value.store(false, memory_order::release);
        callbackTypes.store(0, memory_order::release);
        for (int i = 0; i < (int)CallbackType::Count; ++i) {
            const scoped_lock lock(mtx[i]);
            data[i] = {};
            dataReady[i] = true;
            cv[i].notify_all();
        }
        unique_lock lock(state->mtx);
        state->cv.wait(lock, [&]{ return state->active == 0; });
    }

    shared_ptr<CallbackState> callbackState = make_shared<CallbackState>();
    atomic<int> callbackTypes = 0;
    atomic<bool> reply[int(CallbackType::Count)]{};
    bool dataReady[int(CallbackType::Count)] = {};
    CallbackReply data[int(CallbackType::Count)];
    mutex mtx[int(CallbackType::Count)];
    condition_variable cv[int(CallbackType::Count)];

    mdk::State oldState = mdk::State::Stopped;
#ifdef _WIN32
    function<void(int, const char*)> wasapiFailure;
    unique_ptr<WasapiExclusiveSink> wasapi;
#endif
};

static unordered_map<int64_t, shared_ptr<Player>> players;

// global callbacks
static atomic<int> gCallbackTypes = 0;

#ifdef _WIN32
// The Windows plugin is destroyed before FlutterEngineShutdown. Close
// admission and drain posts from MDK threads before the last engine stops.
static mutex dartPostMutex;
static condition_variable dartPostCv;
static mutex pluginLifecycleMutex;
static bool dartPostEnabled = false;
static uint64_t dartPostGeneration = 0;
static int activeDartPosts = 0;
static int activeWindowsPlugins = 0;

static uint64_t currentDartPostGeneration()
{
    const scoped_lock lock(dartPostMutex);
    return dartPostGeneration;
}

static bool postToDart(Dart_PostCObject post, Dart_Port port,
                       Dart_CObject* message, uint64_t generation)
{
    {
        const scoped_lock lock(dartPostMutex);
        if (!dartPostEnabled || generation != dartPostGeneration)
            return false;
        ++activeDartPosts;
    }
    const bool posted = post(port, message);
    {
        const scoped_lock lock(dartPostMutex);
        if (--activeDartPosts == 0)
            dartPostCv.notify_all();
    }
    return posted;
}
#else
static uint64_t currentDartPostGeneration() { return 0; }

static bool postToDart(Dart_PostCObject post, Dart_Port port,
                       Dart_CObject* message, uint64_t)
{
    return post(port, message);
}
#endif

FVP_EXPORT
#if (__clang__ + 0)
__attribute__((disable_tail_calls))
//[[clang::disable_tail_calls]] // msvc: C5030 + C2220. clang 15: can not mix gnu and c++ attributes
#endif
void MdkSetKey(const char* key)
{
    if (!key)
        return;
    mdk::SetGlobalOption("MDK_KEY", key);
}

FVP_EXPORT void MdkCallbacksRegisterPort(int64_t handle, void* post_c_object, int64_t send_port)
{
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    if (!handle) { // global callbacks
        mdk::setLogHandler([=](mdk::LogLevel level, const char* logMsg){
            const auto type = int(CallbackType::Log);
            if (!(gCallbackTypes & (1 << type)))
                return;
            const auto normalizedLogMsg = normalizeLogMessage(logMsg);
            Dart_CObject t{
                .type = Dart_CObject_kInt64,
                .value = {
                    .as_int64 = type,
                }
            };
            Dart_CObject lv{
                .type = Dart_CObject_kInt64,
                .value = {
                    .as_int64 = (int64_t)level,
                }
            };
            Dart_CObject txt{
                .type = Dart_CObject_kString,
                .value = {
                    .as_string = normalizedLogMsg.c_str(),
                }
            };
            Dart_CObject* arr[] = { &t, &lv, &txt };
            Dart_CObject msg {
                .type = Dart_CObject_kArray,
                .value = {
                    .as_array = {
                        .length = std::size(arr),
                        .values = arr,
                    },
                },
            };
            if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
                cout << __func__ << "postCObject error" << endl; // clog: dead log. why post error?
                return;
            }
        });
#ifdef FVP_VERSION
        clog << "fvp plugin version: " FVP_VERSION << endl;
#endif
        return;
    }
    auto player = make_shared<Player>(handle);
    players[handle] = player;
    const auto tid = this_thread::get_id();

    auto wp = weak_ptr<Player>(player);
    const auto callbackState = player->callbackState;
    auto postEvent = [=](int64_t error, const char* category, const char* description){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return false;
        auto p = callback.get();
        const auto type = int(CallbackType::Event);
        if (!(p->callbackTypes.load(memory_order::acquire) & (1 << type)))
            return false;
        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject err{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = error,
            }
        };
        Dart_CObject cat{
            .type = Dart_CObject_kString,
            .value = {
                .as_string = category,
            }
        };
        Dart_CObject detail{
            .type = Dart_CObject_kString,
            .value = {
                .as_string = description,
            }
        };
        Dart_CObject* arr[] = { &t, &err, &cat, &detail };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            },
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl;
            return false;
        }
        return false;
    };
    player->onEvent([postEvent](const mdk::MediaEvent& e){
        return postEvent(e.error, e.category.data(), e.detail.data());
    });
#ifdef _WIN32
    player->wasapiFailure = [postEvent](int error, const char* detail){
        postEvent(error, "audio.wasapi_exclusive", detail);
    };
#endif

    player->onStateChanged([=](mdk::State s){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return;
        auto p = callback.get();
        const auto type = int(CallbackType::State);
        const auto oldValue = p->oldState;
        p->oldState = s;
        if (!(p->callbackTypes.load(memory_order::acquire) & (1 << type)))
            return;

        unique_lock lock(p->mtx[type]);
        p->dataReady[type] = false;

        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject v0{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)oldValue,
            }
        };
        Dart_CObject v1{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)s,
            }
        };
        Dart_CObject* arr[] = { &t, &v0, &v1 };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            }
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl;
            return;
        }
        if (!p->reply[type].load(memory_order::acquire))
            return;
        if (tid == this_thread::get_id()) {// FIXME: can not convert dart non-static function to native function, and dart object has no address, so func(context, args) is impossible too
            clog << "main thread. won't wait callback" << endl;
            return;
        }
        p->cv[type].wait(lock, [=]{
            return p->dataReady[type] || !(p->callbackTypes.load(memory_order::acquire) & (1 << type));
        });
    });

    player->onMediaStatus([=](mdk::MediaStatus oldValue, mdk::MediaStatus newValue){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return false;
        auto p = callback.get();
#ifdef _WIN32
        if (p->wasapi)
            p->wasapi->onMediaStatus(oldValue, newValue);
#endif
        const auto type = int(CallbackType::MediaStatus);
        if (!(p->callbackTypes.load(memory_order::acquire) & (1 << type)))
            return true;

        unique_lock lock(p->mtx[type]);
        p->dataReady[type] = false;

        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject v0{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)oldValue,
            }
        };
        Dart_CObject v1{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = (int64_t)newValue,
            }
        };
        Dart_CObject* arr[] = { &t, &v0, &v1 };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            }
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << "postCObject error" << endl;
            return true;
        }
        if (!p->reply[type].load(memory_order::acquire))
            return true;
        if (tid == this_thread::get_id()) {// FIXME: can not convert dart non-static function to native function, and dart object has no address, so func(context, args) is impossible too
            clog << "main thread. won't wait callback" << endl;
            return true;
        }
        p->cv[type].wait(lock, [=]{
            return p->dataReady[type] || !(p->callbackTypes.load(memory_order::acquire) & (1 << type));
        });
        return p->data[type].mediaStatus.ret;
    });

    player->onSubtitleText([=](double start, double end, const std::vector<std::string>& texts){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return;
        auto p = callback.get();
        const auto type = int(CallbackType::SubtitleText);
        if (!(p->callbackTypes.load(memory_order::acquire) & (1 << type)))
            return;

        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject v0{
            .type = Dart_CObject_kDouble,
            .value = {
                .as_double = start,
            }
        };
        Dart_CObject v1{
            .type = Dart_CObject_kDouble,
            .value = {
                .as_double = end,
            }
        };
        std::vector<Dart_CObject> textObjs;
        std::vector<Dart_CObject*> textObjPtrs;
        textObjs.reserve(texts.size());
        textObjPtrs.reserve(texts.size());
        for (const auto& s : texts) {
            Dart_CObject txt{
                .type = Dart_CObject_kString,
                .value = {
                    .as_string = s.data(),
                }
            };
            textObjs.push_back(txt);
            textObjPtrs.push_back(&textObjs.back());
        }
        Dart_CObject textArray{
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = (int)textObjPtrs.size(),
                    .values = textObjPtrs.data(),
                },
            }
        };
        Dart_CObject* arr[] = { &t, &v0, &v1, &textArray };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            }
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << "postCObject error" << endl;
            return;
        }
    });

}

FVP_EXPORT void MdkCallbacksUnregisterPort(int64_t handle)
{
    if (!handle) {
        mdk::setLogHandler(nullptr);
        return;
    }

    const auto it = players.find(handle);
    if (it == players.cend()) {
        return;
    }

    auto sp = it->second;
#ifdef _WIN32
    if (sp->wasapi)
        sp->wasapi->detach(*sp);
#endif
    sp->stopCallbacks();
    players.erase(it);
}

#ifdef _WIN32
FVP_EXPORT bool MdkWasapiAttach(int64_t handle)
{
    const auto it = players.find(handle);
    if (it == players.end())
        return false;
    auto& player = *it->second;
    if (player.wasapi)
        return true;
    try {
        player.wasapi = make_unique<WasapiExclusiveSink>(player.wasapiFailure);
        player.wasapi->attach(player);
        return true;
    } catch (...) {
        if (player.wasapi) {
            player.wasapi->detach(player);
            player.wasapi.reset();
        }
        return false;
    }
}

static WasapiExclusiveSink* wasapiSink(int64_t handle)
{
    const auto it = players.find(handle);
    return it == players.end() ? nullptr : it->second->wasapi.get();
}

FVP_EXPORT void MdkWasapiSetVolume(int64_t handle, float volume)
{
    if (auto sink = wasapiSink(handle))
        sink->setVolume(volume);
}

FVP_EXPORT void MdkWasapiPause(int64_t handle, bool paused)
{
    if (auto sink = wasapiSink(handle))
        sink->pause(paused);
}

FVP_EXPORT void MdkWasapiStop(int64_t handle)
{
    if (auto sink = wasapiSink(handle))
        sink->stop();
}

FVP_EXPORT double MdkWasapiPosition(int64_t handle)
{
    const auto sink = wasapiSink(handle);
    return sink ? sink->position() : 0.0;
}

FVP_EXPORT void MdkCallbacksShutdown()
{
    const scoped_lock lifecycleLock(pluginLifecycleMutex);
    bool finalPlugin = false;
    {
        unique_lock lock(dartPostMutex);
        if (--activeWindowsPlugins == 0) {
            finalPlugin = true;
            dartPostEnabled = false;
            ++dartPostGeneration;
            dartPostCv.wait(lock, [] { return activeDartPosts == 0; });
        }
    }
    if (finalPlugin) {
        // MDK may continue logging after the Flutter engine is gone.
        mdk::setLogHandler(nullptr);
        gCallbackTypes = 0;
    }
}

FVP_EXPORT void MdkCallbacksStartup()
{
    const scoped_lock lifecycleLock(pluginLifecycleMutex);
    const scoped_lock lock(dartPostMutex);
    if (activeWindowsPlugins++ == 0)
        ++dartPostGeneration;
    dartPostEnabled = true;
}
#endif

FVP_EXPORT void MdkCallbacksRegisterType(int64_t handle, int type, bool reply)
{
    if (!handle) {
        gCallbackTypes |= (1 << type);
        return;
    }

    const auto it = players.find(handle);
    if (it == players.cend()) {
        return;
    }

    auto sp = it->second;
    sp->reply[type].store(reply, memory_order::release);
    sp->callbackTypes.fetch_or(1 << type, memory_order::release);
}

FVP_EXPORT void MdkCallbacksUnregisterType(int64_t handle, int type)
{
    if (!handle) {
        gCallbackTypes &= ~(1 << type);
        return;
    }

    const auto it = players.find(handle);
    if (it == players.cend()) {
        return;
    }

    auto sp = it->second;
    sp->reply[type].store(false, memory_order::release);
    sp->callbackTypes.fetch_and(~(1 << type), memory_order::release);
    unique_lock lock(sp->mtx[type]);
    sp->data[type] = {};
    sp->dataReady[type] = true;
    sp->cv[type].notify_all();
}

FVP_EXPORT void MdkCallbacksReplyType(int64_t handle, int type, const void* data)
{
    const auto it = players.find(handle);
    if (it == players.cend()) {
        return;
    }

    auto sp = it->second;
    unique_lock lock(sp->mtx[type]);
    if (data) { // has return value or out parameters
        memcpy(&sp->data[type], data, sizeof(CallbackReply));
    }
    sp->dataReady[type] = true;
    sp->cv[type].notify_one();
}

FVP_EXPORT bool MdkPrepare(int64_t handle, int64_t pos, int64_t seekFlags, void* post_c_object, int64_t send_port)
{
    const auto it = players.find(handle);
    if (it == players.cend()) {
        return false;
    }
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    auto sp = it->second;
    auto wp = weak_ptr<Player>(sp);
    const auto callbackState = sp->callbackState;
    const auto tid = this_thread::get_id();
    sp->set(mdk::State::Stopped);
    sp->waitFor(mdk::State::Stopped); // ensure correct state
#ifdef _WIN32
    if (sp->wasapi) {
        sp->wasapi->pause(true);
        sp->wasapi->seek(pos);
    }
#endif
    sp->prepare(pos, [send_port, postCObject, postGeneration, wp, callbackState, tid](int64_t position, bool* boost){
        Player::CallbackGuard callback(wp, callbackState);
        if (!callback)
            return false;
        auto p = callback.get();
        const auto info = p->mediaInfo();
        const auto type = int(CallbackType::Prepared);
        unique_lock lock(p->mtx[type]);
        p->dataReady[type] = false;
        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = type,
            }
        };
        Dart_CObject v{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = position,
            }
        };
// live video duration is 0 when prepared, and then increases to max read time
        Dart_CObject live{
            .type = Dart_CObject_kBool,
            .value = {
                .as_bool = info.duration <= 0,
            }
        };
        Dart_CObject* arr[] = { &t, &v, &live };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            },
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl; // when?
            return false;
        }
        if (!p->reply[type].load(memory_order::acquire))
            return true;
        if (tid == this_thread::get_id()) {// FIXME: can not convert dart non-static function to native function, and dart object has no address, so func(context, args) is impossible too
            clog << __func__ << "callback in main thread. won't wait callback" << endl;
            return true;
        }
        p->cv[type].wait(lock, [=]{
            return p->dataReady[type] || !(p->callbackTypes.load(memory_order::acquire) & (1 << type));
        });
        *boost = p->data[type].prepared.boost;
        return p->data[type].prepared.ret;
    }, mdk::SeekFlag(seekFlags));
    return true;
}

FVP_EXPORT bool MdkSeek(int64_t handle, int64_t pos, int64_t seekFlags, void* post_c_object, int64_t send_port)
{
    const auto it = players.find(handle);
    if (it == players.cend()) {
        return false;
    }
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    auto sp = it->second;
#ifdef _WIN32
    uint64_t seekSerial = 0;
    if (sp->wasapi)
        seekSerial = sp->wasapi->beginSeek(pos);
#endif
    return sp->seek(pos, mdk::SeekFlag(seekFlags), [=](int64_t position){
#ifdef _WIN32
        if (sp->wasapi)
            sp->wasapi->completeSeek(seekSerial, position);
#endif
        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = CallbackType::Seek,
            }
        };
        Dart_CObject v{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = position,
            }
        };
        Dart_CObject* arr[] = { &t, &v };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            },
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl; // when?
            return false;
        }
        return true;
    });
}

extern "C" void* MdkGetPlayerVid(int64_t texId);

FVP_EXPORT bool MdkSnapshot(int64_t handle, int64_t texId, int w, int h, void* post_c_object, int64_t send_port)
{
    const auto it = players.find(handle);
    if (it == players.cend()) {
        return false;
    }
    const auto postCObject = reinterpret_cast<bool(*)(Dart_Port, Dart_CObject*)>(post_c_object);
    const auto postGeneration = currentDartPostGeneration();
    auto sp = it->second;
    Player::SnapshotRequest req{
        .width = w,
        .height = h,
    };
    sp->snapshot(&req, [=](const Player::SnapshotRequest* ret, double frameTime)->string {
        Dart_CObject t{
            .type = Dart_CObject_kInt64,
            .value = {
                .as_int64 = CallbackType::Snapshot,
            }
        };
        Dart_CObject v{
            .type = Dart_CObject_kTypedData, // copy to dart. External: no copy
            .value = {
                .as_typed_data = {
                    .type = Dart_TypedData_kUint8,
                    .length = ret->stride * ret->height,
                    .values = ret->data,
                },
            }
        };
        Dart_CObject* arr[] = { &t, &v };
        Dart_CObject msg {
            .type = Dart_CObject_kArray,
            .value = {
                .as_array = {
                    .length = std::size(arr),
                    .values = arr,
                },
            },
        };
        if (!postToDart(postCObject, send_port, &msg, postGeneration)) {
            clog << __func__ << __LINE__ << " postCObject error" << endl; // when?
            return {};
        }
        return {};
    }
#ifdef __ANDROID__
        , MdkGetPlayerVid(texId)
#endif
    );
    return true;
}
