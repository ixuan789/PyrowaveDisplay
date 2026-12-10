#pragma once

#include <functional>
#include <string>

namespace usbdisplay {

// Log levels match PwLogLevel in pw_core.h
constexpr int kLogDebug = 0;
constexpr int kLogInfo  = 1;
constexpr int kLogWarn  = 2;
constexpr int kLogError = 3;

using LogFn = std::function<void(int level, const std::string &msg)>;

inline void emit_log(const LogFn &fn, int level, const std::string &msg) {
    if (fn) {
        fn(level, msg);
    }
}

} // namespace usbdisplay
