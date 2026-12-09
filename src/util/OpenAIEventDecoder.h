#pragma once
#include "AUI/Json/AJson.h"
#include <algorithm>
#include <functional>
#include <string>

namespace util {
// Incremental SSE decoding: consume complete events only, including CRLF and multi-line data fields.
class OpenAIEventDecoder {
public:
    explicit OpenAIEventDecoder(std::function<void(AJson)> consume) : mConsume(std::move(consume)) {}

    void feed(std::string_view data) {
        if (mDone)
            return;
        mBuffer += data;
        if (mBuffer.size() > 8 * 1024 * 1024)
            throw AException("LLM SSE event exceeds 8 MiB");
        for (;;) {
            const auto lf = mBuffer.find("\n\n");
            const auto crlf = mBuffer.find("\r\n\r\n");
            const auto end = std::min(lf, crlf);
            if (end == std::string::npos)
                return;
            const auto length = end == crlf ? 4 : 2;
            auto event = mBuffer.substr(0, end);
            mBuffer.erase(0, end + length);
            dispatch(event);
            if (mDone) {
                mBuffer.clear();
                return;
            }
        }
    }

    void finish() {
        if (!mDone && !mBuffer.empty())
            dispatch(mBuffer);
        mBuffer.clear();
    }

private:
    std::function<void(AJson)> mConsume;
    std::string mBuffer;
    bool mDone = false;

    void dispatch(std::string_view event) {
        std::string data;
        bool hasData = false;
        while (!event.empty()) {
            const auto end = event.find('\n');
            auto line = event.substr(0, end);
            if (line.ends_with('\r'))
                line.remove_suffix(1);
            if (line.starts_with("data:")) {
                line.remove_prefix(5);
                if (line.starts_with(' '))
                    line.remove_prefix(1);
                if (hasData)
                    data += '\n';
                data += line;
                hasData = true;
            }
            if (end == std::string_view::npos)
                break;
            event.remove_prefix(end + 1);
        }
        if (data == "[DONE]") {
            mDone = true;
            return;
        }
        if (!data.empty())
            mConsume(AJson::fromString(data));
    }
};
}   // namespace util
