#pragma once

#include <AUI/IO/AFileOutputStream.h>
#include <AUI/IO/AIOException.h>
#include <AUI/IO/APath.h>
#include <AUI/Platform/AProcess.h>
#include <AUI/Platform/ErrorToException.h>
#include <AUI/Util/kAUI.h>

#include <cstdio>
#include <atomic>

#if AUI_PLATFORM_WIN
#include <Windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace util {

/** Publishes a complete file in the same directory. With replace disabled, an existing target wins. */
inline void publishFile(const APath& path, AStringView content, bool replace = true) {
    static std::atomic_uint64_t serial = 0;
    const auto temp = path.parent() /
                      "{}.tmp.{}.{}"_format(path.filename(), AProcess::self()->getPid(), serial.fetch_add(1));
    AUI_DEFER {
        try {
            if (temp.isRegularFileExists()) {
                temp.removeFile();
            }
        } catch (const AException&) {
        }
    };
    {
        AFileOutputStream stream(temp);
#if !AUI_PLATFORM_WIN
        struct stat original {};
        if (replace && ::stat(path.toStdString().c_str(), &original) == 0) {
            temp.chmod(static_cast<int>(original.st_mode & 0777));
        }
#endif
        stream << AString(content);
    }
#if AUI_PLATFORM_WIN
    const auto from = aui::win32::toWchar(temp);
    const auto to = aui::win32::toWchar(path);
    if (!MoveFileExW(from.c_str(), to.c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0)) {
#else
    const auto from = temp.toStdString();
    const auto to = path.toStdString();
    const auto result = replace ? std::rename(from.c_str(), to.c_str()) : ::link(from.c_str(), to.c_str());
    if (result != 0) {
#endif
        const auto error = aui::impl::formatSystemError();
        throw AIOException("Could not publish {}: {}"_format(path, error.description));
    }
}

}   // namespace util
