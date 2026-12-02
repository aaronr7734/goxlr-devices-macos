#pragma once

// Small wrappers over the Core Audio HAL client API, shared by the helper and
// the probe.

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>

#include <string>
#include <vector>

namespace hal {

inline AudioObjectPropertyAddress Address(AudioObjectPropertySelector selector,
    AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal)
{
    return {selector, scope, kAudioObjectPropertyElementMain};
}

inline UInt32 GetUInt(AudioObjectID object,
    AudioObjectPropertySelector selector,
    AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal)
{
    auto address = Address(selector, scope);
    UInt32 value = 0;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value) != noErr) {
        return 0;
    }
    return value;
}

inline std::string GetString(AudioObjectID object, AudioObjectPropertySelector selector)
{
    auto address = Address(selector);
    CFStringRef value = nullptr;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value) != noErr ||
        value == nullptr) {
        return {};
    }
    char buffer[512] = {};
    CFStringGetCString(value, buffer, sizeof(buffer), kCFStringEncodingUTF8);
    CFRelease(value);
    return buffer;
}

// Reads a property whose value is a CF object. The caller releases it.
inline CFTypeRef GetCFProperty(AudioObjectID object, AudioObjectPropertySelector selector)
{
    auto address = Address(selector);
    CFTypeRef value = nullptr;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value) != noErr) {
        return nullptr;
    }
    return value;
}

inline OSStatus SetCFProperty(AudioObjectID object,
    AudioObjectPropertySelector selector,
    CFPropertyListRef value)
{
    auto address = Address(selector);
    return AudioObjectSetPropertyData(object, &address, 0, nullptr, sizeof(value), &value);
}

// Channel count of each stream buffer in the given scope, in order.
inline std::vector<UInt32> StreamLayout(AudioObjectID device, AudioObjectPropertyScope scope)
{
    auto address = Address(kAudioDevicePropertyStreamConfiguration, scope);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) != noErr ||
        size == 0) {
        return {};
    }
    std::vector<UInt8> storage(size);
    auto* list = reinterpret_cast<AudioBufferList*>(storage.data());
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, list) != noErr) {
        return {};
    }
    std::vector<UInt32> layout;
    for (UInt32 i = 0; i < list->mNumberBuffers; i++) {
        layout.push_back(list->mBuffers[i].mNumberChannels);
    }
    return layout;
}

inline UInt32 ChannelCount(AudioObjectID device, AudioObjectPropertyScope scope)
{
    UInt32 total = 0;
    for (UInt32 channels : StreamLayout(device, scope)) {
        total += channels;
    }
    return total;
}

inline std::vector<AudioObjectID> AllDevices()
{
    auto address = Address(kAudioHardwarePropertyDevices);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, nullptr, &size) !=
        noErr) {
        return {};
    }
    std::vector<AudioObjectID> devices(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(
            kAudioObjectSystemObject, &address, 0, nullptr, &size, devices.data()) != noErr) {
        return {};
    }
    return devices;
}

// Finds a device by UID, including hidden devices.
inline AudioObjectID DeviceForUID(const char* uid)
{
    auto address = Address(kAudioHardwarePropertyTranslateUIDToDevice);
    CFStringRef uidString = CFStringCreateWithCString(nullptr, uid, kCFStringEncodingUTF8);
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    OSStatus status = AudioObjectGetPropertyData(kAudioObjectSystemObject,
        &address,
        sizeof(uidString),
        &uidString,
        &size,
        &device);
    CFRelease(uidString);
    return status == noErr ? device : kAudioObjectUnknown;
}

inline bool IsAlive(AudioObjectID device)
{
    return GetUInt(device, kAudioDevicePropertyDeviceIsAlive) != 0;
}

inline bool IsRunning(AudioObjectID device)
{
    return GetUInt(device, kAudioDevicePropertyDeviceIsRunning) != 0;
}

// Makes the HAL deliver property notifications on its own thread rather than
// the main run loop. Call once at startup.
inline void UseHALNotificationThread()
{
    auto address = Address(kAudioHardwarePropertyRunLoop);
    CFRunLoopRef runLoop = nullptr;
    AudioObjectSetPropertyData(
        kAudioObjectSystemObject, &address, 0, nullptr, sizeof(runLoop), &runLoop);
}

} // namespace hal
