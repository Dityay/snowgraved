// Platform binder thread-pool entry points that the NDK does not ship.
// The device's /system/lib64/libbinder_ndk.so exports them; we declare them
// here and link that library.
#pragma once

#include <android/binder_ibinder.h>

extern "C" {
void ABinderProcess_setThreadPoolMaxThreadCount(int32_t num_threads);
void ABinderProcess_startThreadPool();
void ABinderProcess_joinThreadPool();
}
