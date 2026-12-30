#pragma once
#include "AUI/Common/AObject.h"
#include "AUI/Common/AString.h"
#include "AUI/Curl/AWebsocket.h"
#include "AUI/Thread/AFuture.h"

class WhisperLive: public AObject {
public:
    struct Config {
        AString endpoint = "ws://localhost:9001";
        AString language = "en";
        AString model = "base";
    };
    WhisperLive(Config config);
    ~WhisperLive() override;

    void writePcm16khz(std::vector<float> samples);

    bool connected() const noexcept {
        return mConnected;
    }

    struct Segment {
        float start{};
        float end{};
        AString text;
        bool completed{};
    };

    emits<AVector<Segment>> update;
    emits<> closed;

private:
    AArc<AWebsocket> mWebsocket;
    AFuture<> mRun = nullptr;   // AWebsocket::run() blocks until the connection is over
    bool mConnected = false;
};
