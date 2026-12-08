#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>

#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#endif

namespace snowgraved {

inline constexpr const char* kProcessName =
#ifdef DEBUG_LOG
    "snowgraved-debug";
#else
    "snowgraved";
#endif

inline constexpr const char* kDebugLogFile = "/data/vendor/thermal/snowgraved.log";

inline bool debug_enabled() {
#ifdef DEBUG_LOG
    return true;
#elif defined(__ANDROID__)
    char value[PROP_VALUE_MAX] = {};
    int len = __system_property_get("persist.vendor.snowgraved.debug", value);
    if (len <= 0) return false;
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0;
#else
    return false;
#endif
}

inline void klog(const std::string& msg) {
    std::printf("%s: %s\n", kProcessName, msg.c_str());
    std::fflush(stdout);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, kProcessName, "%s", msg.c_str());
    int fd = ::open("/dev/kmsg", O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd >= 0) {
        std::string line = std::string("<6>") + kProcessName + ": " + msg + "\n";
        (void)::write(fd, line.data(), line.size());
        ::close(fd);
    }
    if (debug_enabled()) {
        int lfd = ::open(kDebugLogFile, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (lfd >= 0) {
            std::string line = std::string(kProcessName) + ": " + msg + "\n";
            (void)::write(lfd, line.data(), line.size());
            ::close(lfd);
        }
    }
#endif
}

inline void klog_debug(const std::string& msg) {
    if (debug_enabled()) {
        klog(msg);
    }
}

}  // namespace snowgraved
