#pragma once

// Everything the plug-in, the helper and the probe must agree on.

#include <CoreAudio/AudioHardwareBase.h>
#include <CoreFoundation/CoreFoundation.h>

#include <cmath>

// GOXLR_DEVICES_ID, the identifier prefix, comes from CMakeLists.txt.
#ifndef GOXLR_DEVICES_ID
#error "GOXLR_DEVICES_ID must be defined by the build"
#endif

namespace goxlr {

constexpr UInt32 kSampleRate = 48000;
constexpr UInt32 kPairChannels = 2;

// The bridge's input carries what apps play, laid out like GoXLR outputs
// 1-10. Its output carries what the GoXLR records on inputs 1-6.
constexpr UInt32 kBridgeInputChannels = 10;
constexpr UInt32 kBridgeOutputChannels = 6;

constexpr const char* kLogSubsystem = GOXLR_DEVICES_ID;
constexpr const char* kUIDPrefix = GOXLR_DEVICES_ID ".";
constexpr const char* kBridgeUID = GOXLR_DEVICES_ID ".bridge";
constexpr const char* kAggregateUID = GOXLR_DEVICES_ID ".aggregate";

// Custom properties on the bridge device.
//
// kTimelineProperty
//   set: the GoXLR's current timeline, see EncodeTimeline
//   get: the plug-in clock's state, a CFDictionary with kClockAcquisitionsKey
//        (CFNumber, 0 until the clock has locked) and kClockRateKey (CFNumber,
//        the clock's rate relative to nominal)
// kPresentProperty
//   set/get: CFNumber, 1 while the GoXLR is connected, 0 once it is unplugged
constexpr AudioObjectPropertySelector kTimelineProperty = 'gxtl';
constexpr AudioObjectPropertySelector kPresentProperty = 'gxpr';

#define GOXLR_CLOCK_ACQUISITIONS_KEY "acquisitions"
#define GOXLR_CLOCK_RATE_KEY "rate"

struct Timeline
{
    Float64 sampleTime; // a GoXLR sample time
    Float64 hostTime;   // the host time it occurred at
    Float64 rateScalar; // actual host ticks per frame / nominal
};

// Encoded as a CFArray of three CFNumbers, in field order.
inline CFArrayRef EncodeTimeline(const Timeline& timeline)
{
    const Float64 fields[3] = {timeline.sampleTime, timeline.hostTime, timeline.rateScalar};
    CFNumberRef numbers[3];
    for (int i = 0; i < 3; i++) {
        numbers[i] = CFNumberCreate(nullptr, kCFNumberFloat64Type, &fields[i]);
    }
    CFArrayRef array = CFArrayCreate(
        nullptr, reinterpret_cast<const void**>(numbers), 3, &kCFTypeArrayCallBacks);
    for (CFNumberRef number : numbers) {
        CFRelease(number);
    }
    return array;
}

inline bool DecodeTimeline(CFPropertyListRef value, Timeline& timeline)
{
    if (value == nullptr || CFGetTypeID(value) != CFArrayGetTypeID()) {
        return false;
    }
    auto array = static_cast<CFArrayRef>(value);
    if (CFArrayGetCount(array) != 3) {
        return false;
    }
    Float64 fields[3] = {};
    for (CFIndex i = 0; i < 3; i++) {
        auto number = static_cast<CFNumberRef>(CFArrayGetValueAtIndex(array, i));
        if (CFGetTypeID(number) != CFNumberGetTypeID() ||
            !CFNumberGetValue(number, kCFNumberFloat64Type, &fields[i]) ||
            !std::isfinite(fields[i])) {
            return false;
        }
    }
    timeline = {fields[0], fields[1], fields[2]};
    return true;
}

} // namespace goxlr
