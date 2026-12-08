// Platform binder entry points that the NDK does not ship.
// The device's /system/lib64/libbinder_ndk.so exports them; we declare them
// here and link that library.
#pragma once

#include <android/binder_ibinder.h>
#include <android/binder_status.h>

extern "C" {
binder_status_t AServiceManager_addService(AIBinder* binder, const char* instance);
AIBinder* AServiceManager_checkService(const char* instance);
}
