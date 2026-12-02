// GoXLR Devices helper.
//
// Waits for both the GoXLR and the plug-in's hidden bridge device, joins them
// in a private aggregate clocked by the GoXLR, and copies audio between them:
//
//   bridge input  ch 1-10  ->  GoXLR output ch 1-10
//   GoXLR input   ch 1-6   ->  bridge output ch 1-6
//
// It also sends the plug-in the GoXLR's timeline, so the plug-in's clock
// runs at the GoXLR's rate and nothing needs resampling, and tells it when
// the GoXLR is unplugged.

#include "HAL.h"
#include "Permission.h"
#include "Protocol.h"

#include <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>
#include <os/log.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

using namespace goxlr;

constexpr const char* kAggregateName = "GoXLR Devices (private)";
constexpr const char* kGoXLRName = "GoXLR";
constexpr const char* kGoXLRManufacturer = "TC-Helicon";
constexpr UInt32 kGoXLROutputChannels = 10;
constexpr UInt32 kGoXLRInputChannelsMin = kBridgeOutputChannels;

constexpr UInt32 kDefaultBufferFrames = 256;
constexpr UInt64 kTimelineIntervalNs = NSEC_PER_SEC / 4;
constexpr UInt64 kTimelineStartDelayNs = NSEC_PER_SEC / 2;
constexpr UInt64 kHealthCheckIntervalNs = 5 * NSEC_PER_SEC;
constexpr UInt64 kBusyBridgeRetryNs = NSEC_PER_SEC / 5;

// About two seconds of failed timeline updates. The clock would drift from
// then on, so the helper exits and launchd starts a fresh one.
constexpr unsigned kTimelineFailureLimit = 8;

os_log_t Log()
{
    static os_log_t log = os_log_create(kLogSubsystem, "helper");
    return log;
}

// The full-size GoXLR: named "GoXLR", made by TC-Helicon, with ten output
// channels and at least six inputs. Matching on these rather than the UID
// keeps it working on any USB port, since the UID includes the port.
AudioObjectID FindGoXLR()
{
    for (AudioObjectID device : hal::AllDevices()) {
        if (hal::GetString(device, kAudioObjectPropertyName) == kGoXLRName &&
            hal::GetString(device, kAudioObjectPropertyManufacturer) == kGoXLRManufacturer &&
            hal::ChannelCount(device, kAudioObjectPropertyScopeOutput) == kGoXLROutputChannels &&
            hal::ChannelCount(device, kAudioObjectPropertyScopeInput) >= kGoXLRInputChannelsMin &&
            hal::IsAlive(device)) { // a device being unplugged can still be listed
            return device;
        }
    }
    return kAudioObjectUnknown;
}

// The aggregate's buffers come in sub-device order, GoXLR first: input
// buffers [GoXLR, bridge] and output buffers [GoXLR, bridge]. The layout is
// checked on every cycle, because coreaudiod rebuilds the bridge when the
// plug-in adds or removes devices and the aggregate can briefly lose it.
OSStatus IOProc(AudioObjectID device,
    const AudioTimeStamp* now,
    const AudioBufferList* input,
    const AudioTimeStamp* inputTime,
    AudioBufferList* output,
    const AudioTimeStamp* outputTime,
    void* context)
{
    if (input->mNumberBuffers < 2 || output->mNumberBuffers < 2) {
        return noErr; // output buffers arrive zeroed, so this plays silence
    }
    const AudioBuffer& goxlrIn = input->mBuffers[0];
    const AudioBuffer& bridgeIn = input->mBuffers[1];
    AudioBuffer& goxlrOut = output->mBuffers[0];
    AudioBuffer& bridgeOut = output->mBuffers[1];

    // Played audio: bridge input and GoXLR output share the same ten-channel
    // layout, so this is a straight copy.
    if (bridgeIn.mData != nullptr && goxlrOut.mData != nullptr &&
        bridgeIn.mNumberChannels == kBridgeInputChannels &&
        goxlrOut.mNumberChannels == kBridgeInputChannels) {
        std::memcpy(goxlrOut.mData, bridgeIn.mData,
            std::min(bridgeIn.mDataByteSize, goxlrOut.mDataByteSize));
    }

    // Recorded audio: the first six GoXLR input channels, unchanged.
    const UInt32 goxlrChannels = goxlrIn.mNumberChannels;
    if (goxlrIn.mData != nullptr && bridgeOut.mData != nullptr &&
        goxlrChannels >= kBridgeOutputChannels &&
        bridgeOut.mNumberChannels == kBridgeOutputChannels) {
        const UInt32 frames =
            std::min(goxlrIn.mDataByteSize / (sizeof(Float32) * goxlrChannels),
                bridgeOut.mDataByteSize / (sizeof(Float32) * kBridgeOutputChannels));
        const auto* src = static_cast<const Float32*>(goxlrIn.mData);
        auto* dst = static_cast<Float32*>(bridgeOut.mData);
        for (UInt32 f = 0; f < frames; f++) {
            std::memcpy(dst + f * kBridgeOutputChannels,
                src + f * goxlrChannels,
                sizeof(Float32) * kBridgeOutputChannels);
        }
    }

    return noErr;
}

// coreaudiod and the plug-in are shared by every account on the Mac, but
// each logged-in user runs a helper. Only the helper of the user at the
// console (the active session under fast user switching) drives the GoXLR.
bool IsConsoleUser()
{
    uid_t uid = 0;
    CFStringRef name = SCDynamicStoreCopyConsoleUser(nullptr, &uid, nullptr);
    if (name == nullptr) {
        return false; // nobody logged in at the console, e.g. the login window
    }
    CFRelease(name);
    return uid == getuid();
}

// The bridge's object ID is not stable: coreaudiod rebuilds every object of
// the plug-in, the bridge included, whenever the plug-in adds or removes
// devices. So it is looked up by UID each time it is needed, never cached.
AudioObjectID FindBridge()
{
    return hal::DeviceForUID(kBridgeUID);
}

void SetGoXLRPresent(AudioObjectID bridge, bool present)
{
    const int value = present ? 1 : 0;
    CFNumberRef number = CFNumberCreate(nullptr, kCFNumberIntType, &value);
    hal::SetCFProperty(bridge, kPresentProperty, number);
    CFRelease(number);
    if (!present) {
        os_log(Log(), "GoXLR disconnected");
    }
}

// All methods run on one serial queue.
class Bridge
{
public:
    Bridge(UInt32 bufferFrames, dispatch_queue_t queue)
        : bufferFrames_(bufferFrames)
        , queue_(queue)
        , reconcile_(dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, queue))
        , timelineTimer_(dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue))
    {
        dispatch_source_set_event_handler(timelineTimer_, ^{
          SendTimeline();
        });
        // Starts suspended; it only runs while the bridge does.

        // Device-list changes and other triggers arrive in bursts (the
        // plug-in adds eight devices at once), so they are merged into one
        // Reconcile.
        dispatch_source_set_event_handler(reconcile_, ^{
          Reconcile();
        });
        dispatch_resume(reconcile_);
    }

    // Asks for a Reconcile soon; safe from any thread.
    void RequestReconcile()
    {
        dispatch_source_merge_data(reconcile_, 1);
    }

    // Brings the running state in line with which devices exist.
    void Reconcile()
    {
        const bool consoleUser = IsConsoleUser();

        if (aggregate_ != kAudioObjectUnknown) {
            if (!consoleUser) {
                // Another user's session is now active; their helper takes
                // over. The plug-in's grace period keeps the devices in
                // place if it does so within two seconds.
                os_log(Log(), "user session no longer active");
                Stop();
                return;
            }
            if (hal::IsAlive(goxlr_) && hal::IsAlive(aggregate_) && hal::IsRunning(aggregate_)) {
                return;
            }
            if (FindGoXLR() == kAudioObjectUnknown) {
                SetGoXLRPresent(FindBridge(), false);
            }
            Stop();
        }

        const AudioObjectID goxlr = FindGoXLR();
        const AudioObjectID bridge = FindBridge();
        if (goxlr == kAudioObjectUnknown || bridge == kAudioObjectUnknown) {
            if (!waitingLogged_) {
                os_log(Log(),
                    "waiting: GoXLR %{public}s, bridge %{public}s",
                    goxlr ? "present" : "absent",
                    bridge ? "present" : "absent");
                waitingLogged_ = true;
            }
            return;
        }

        if (!consoleUser) {
            LogWaitingOnce(waitingForSessionLogged_, "waiting: this user's session is not active");
            return;
        }
        // Another user's helper may still be running the bridge right after
        // a session switch. Two helpers would both play into the GoXLR.
        if (hal::GetUInt(bridge, kAudioDevicePropertyDeviceIsRunningSomewhere) != 0) {
            LogWaitingOnce(waitingForBridgeLogged_, "waiting: the bridge is in use by another helper");
            // The other helper's teardown sends this process no notification,
            // so check again soon; the plug-in keeps the devices for 2 s.
            ReconcileAfter(kBusyBridgeRetryNs);
            return;
        }
        waitingForSessionLogged_ = false;
        waitingForBridgeLogged_ = false;

        if (!MicrophoneReady()) {
            return;
        }

        const UInt64 now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now < nextAttemptNs_) {
            return;
        }
        if (Start(goxlr, bridge)) {
            failures_ = 0;
            nextAttemptNs_ = 0;
        } else {
            // Back off so a persistent failure can't become a tight
            // create/destroy loop against coreaudiod.
            failures_ = std::min(failures_ + 1, 6u);
            const UInt64 delaySeconds = 1ull << failures_; // 2 s up to 64 s
            nextAttemptNs_ = now + delaySeconds * NSEC_PER_SEC;
            os_log_error(Log(), "start failed, retrying in %llu s", delaySeconds);
        }
    }

    void Stop()
    {
        if (aggregate_ == kAudioObjectUnknown) {
            return;
        }
        dispatch_suspend(timelineTimer_);
        AudioDeviceStop(aggregate_, procID_);
        AudioDeviceDestroyIOProcID(aggregate_, procID_);
        AudioHardwareDestroyAggregateDevice(aggregate_);
        os_log(Log(), "stopped");
        aggregate_ = kAudioObjectUnknown;
        procID_ = nullptr;
        goxlr_ = kAudioObjectUnknown;
    }

private:
    void ReconcileAfter(UInt64 delayNs)
    {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayNs), queue_, ^{
          dispatch_source_merge_data(reconcile_, 1);
        });
    }

    static void LogWaitingOnce(bool& logged, const char* message)
    {
        if (!logged) {
            os_log(Log(), "%{public}s", message);
            logged = true;
        }
    }

    // Starting input without microphone permission makes coreaudiod raise
    // the prompt from inside its IO path, where it can stall long enough for
    // the audio server to be restarted. So ask first.
    bool MicrophoneReady()
    {
        switch (CheckMicrophoneAccess()) {
        case MicrophoneAccess::Granted:
            deniedLogged_ = false;
            return true;
        case MicrophoneAccess::Undetermined:
            if (!permissionRequested_) {
                permissionRequested_ = true;
                os_log(Log(), "asking for microphone permission");
                RequestMicrophoneAccess(^(bool granted) {
                  os_log(Log(), "microphone permission %{public}s", granted ? "granted" : "denied");
                  // Start straight away, and ask again later if the prompt
                  // was dismissed without an answer.
                  dispatch_async(queue_, ^{
                    permissionRequested_ = false;
                    ReconcileAfter(0);
                  });
                });
            }
            return false;
        case MicrophoneAccess::Denied:
            if (!deniedLogged_) {
                os_log_error(Log(),
                    "microphone permission denied; allow GoXLR Devices Helper in "
                    "System Settings > Privacy & Security > Microphone");
                deniedLogged_ = true;
            }
            return false;
        }
        return false;
    }

    bool Start(AudioObjectID goxlr, AudioObjectID bridge)
    {
        const std::string goxlrUID = hal::GetString(goxlr, kAudioDevicePropertyDeviceUID);
        if (goxlrUID.empty()) {
            os_log_error(Log(), "GoXLR has no UID");
            return false;
        }

        Float64 rate = 0;
        UInt32 size = sizeof(rate);
        auto rateAddress = hal::Address(kAudioDevicePropertyNominalSampleRate);
        AudioObjectGetPropertyData(goxlr, &rateAddress, 0, nullptr, &size, &rate);
        if (rate != kSampleRate) {
            os_log_error(Log(),
                "GoXLR runs at %.0f Hz; set it to %u Hz in Audio MIDI Setup",
                rate,
                static_cast<unsigned>(kSampleRate));
            return false;
        }

        const AudioObjectID aggregate = CreateAggregate(goxlrUID);
        if (aggregate == kAudioObjectUnknown) {
            return false;
        }

        AudioDeviceIOProcID procID = nullptr;
        OSStatus status = noErr;
        if (!ResolveLayout(aggregate)) {
            status = kAudioHardwareBadDeviceError;
        }
        if (status == noErr) {
            auto bufferAddress = hal::Address(kAudioDevicePropertyBufferFrameSize);
            AudioObjectSetPropertyData(
                aggregate, &bufferAddress, 0, nullptr, sizeof(bufferFrames_), &bufferFrames_);
            status = AudioDeviceCreateIOProcID(aggregate, IOProc, nullptr, &procID);
            if (status != noErr) {
                os_log_error(Log(), "AudioDeviceCreateIOProcID failed: %d", static_cast<int>(status));
            }
        }
        if (status == noErr) {
            SetGoXLRPresent(bridge, true);
            status = AudioDeviceStart(aggregate, procID);
            if (status != noErr) {
                os_log_error(Log(), "AudioDeviceStart failed: %d", static_cast<int>(status));
            }
        }
        if (status != noErr) {
            if (procID != nullptr) {
                AudioDeviceDestroyIOProcID(aggregate, procID);
            }
            AudioHardwareDestroyAggregateDevice(aggregate);
            return false;
        }

        aggregate_ = aggregate;
        procID_ = procID;
        goxlr_ = goxlr;
        waitingLogged_ = false;
        timelineFailures_ = 0;
        // The aggregate's first time readings, taken as it starts, carry a
        // meaningless sample time, so the first update waits a moment.
        dispatch_source_set_timer(timelineTimer_,
            dispatch_time(DISPATCH_TIME_NOW, kTimelineStartDelayNs),
            kTimelineIntervalNs,
            50 * NSEC_PER_MSEC);
        dispatch_resume(timelineTimer_);
        os_log(Log(),
            "running: GoXLR %{public}s, buffer %u frames",
            goxlrUID.c_str(),
            static_cast<unsigned>(bufferFrames_));
        return true;
    }

    AudioObjectID CreateAggregate(const std::string& goxlrUID)
    {
        auto newDict = [] {
            return CFDictionaryCreateMutable(
                nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        };
        const int zero = 0;
        const int one = 1;
        CFNumberRef zeroNumber = CFNumberCreate(nullptr, kCFNumberIntType, &zero);
        CFNumberRef oneNumber = CFNumberCreate(nullptr, kCFNumberIntType, &one);
        CFStringRef goxlrUIDString =
            CFStringCreateWithCString(nullptr, goxlrUID.c_str(), kCFStringEncodingUTF8);
        CFStringRef bridgeUIDString =
            CFStringCreateWithCString(nullptr, kBridgeUID, kCFStringEncodingUTF8);
        CFStringRef aggregateUIDString =
            CFStringCreateWithCString(nullptr, kAggregateUID, kCFStringEncodingUTF8);
        CFStringRef aggregateNameString =
            CFStringCreateWithCString(nullptr, kAggregateName, kCFStringEncodingUTF8);

        CFMutableDictionaryRef goxlrSub = newDict();
        CFDictionarySetValue(goxlrSub, CFSTR(kAudioSubDeviceUIDKey), goxlrUIDString);

        // No drift compensation: the plug-in runs on the GoXLR's timeline
        // (see SendTimeline), so the bridge needs no resampling.
        CFMutableDictionaryRef bridgeSub = newDict();
        CFDictionarySetValue(bridgeSub, CFSTR(kAudioSubDeviceUIDKey), bridgeUIDString);
        CFDictionarySetValue(bridgeSub, CFSTR(kAudioSubDeviceDriftCompensationKey), zeroNumber);

        const void* subs[] = {goxlrSub, bridgeSub};
        CFArrayRef subDevices = CFArrayCreate(nullptr, subs, 2, &kCFTypeArrayCallBacks);

        CFMutableDictionaryRef description = newDict();
        CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceNameKey), aggregateNameString);
        CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceUIDKey), aggregateUIDString);
        CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceMainSubDeviceKey), goxlrUIDString);
        CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceIsPrivateKey), oneNumber);
        CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceIsStackedKey), zeroNumber);
        CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceSubDeviceListKey), subDevices);

        AudioObjectID aggregate = kAudioObjectUnknown;
        const OSStatus status = AudioHardwareCreateAggregateDevice(description, &aggregate);

        for (CFTypeRef object : std::initializer_list<CFTypeRef>{description, subDevices, bridgeSub,
                 goxlrSub, aggregateNameString, aggregateUIDString, bridgeUIDString, goxlrUIDString,
                 oneNumber, zeroNumber}) {
            CFRelease(object);
        }

        if (status != noErr) {
            os_log_error(Log(), "creating aggregate failed: %d", static_cast<int>(status));
            return kAudioObjectUnknown;
        }
        return aggregate;
    }

    // Expect input buffers [GoXLR inputs, bridge 10] and output buffers
    // [GoXLR 10, bridge 6]. Anything else means the hardware or the plug-in
    // is not what this helper was written for, so refuse to run.
    bool ResolveLayout(AudioObjectID aggregate)
    {
        const auto inputs = hal::StreamLayout(aggregate, kAudioObjectPropertyScopeInput);
        const auto outputs = hal::StreamLayout(aggregate, kAudioObjectPropertyScopeOutput);

        const bool inputsOK = inputs.size() == 2 && inputs[0] >= kGoXLRInputChannelsMin &&
                              inputs[1] == kBridgeInputChannels;
        const bool outputsOK = outputs.size() == 2 && outputs[0] == kGoXLROutputChannels &&
                               outputs[1] == kBridgeOutputChannels;
        if (!inputsOK || !outputsOK) {
            os_log_error(Log(),
                "unexpected aggregate layout: %zu input buffers (%u, %u), "
                "%zu output buffers (%u, %u)",
                inputs.size(),
                inputs.size() > 0 ? inputs[0] : 0,
                inputs.size() > 1 ? inputs[1] : 0,
                outputs.size(),
                outputs.size() > 0 ? outputs[0] : 0,
                outputs.size() > 1 ? outputs[1] : 0);
            return false;
        }
        return true;
    }

    // Sends the plug-in the aggregate's current timeline. The GoXLR is the
    // aggregate's main sub-device, so this is the GoXLR's clock.
    void SendTimeline()
    {
        AudioTimeStamp now = {};
        constexpr UInt32 kNeeded = kAudioTimeStampSampleHostTimeValid | kAudioTimeStampRateScalarValid;
        OSStatus status = AudioDeviceGetCurrentTime(aggregate_, &now);
        if (status == noErr && (now.mFlags & kNeeded) == kNeeded) {
            CFArrayRef timeline =
                EncodeTimeline({now.mSampleTime, Float64(now.mHostTime), now.mRateScalar});
            status = hal::SetCFProperty(FindBridge(), kTimelineProperty, timeline);
            CFRelease(timeline);
            if (status == noErr) {
                timelineFailures_ = 0;
                return;
            }
        }
        // A not-yet-running aggregate fails here briefly; that is expected.
        if (++timelineFailures_ >= kTimelineFailureLimit) {
            os_log_error(Log(),
                "cannot send the GoXLR timeline (%d), exiting so launchd restarts the helper",
                static_cast<int>(status));
            std::_Exit(1);
        }
    }

    UInt32 bufferFrames_;
    dispatch_queue_t queue_;
    dispatch_source_t reconcile_;
    dispatch_source_t timelineTimer_;
    AudioObjectID aggregate_ = kAudioObjectUnknown;
    AudioObjectID goxlr_ = kAudioObjectUnknown;
    AudioDeviceIOProcID procID_ = nullptr;
    bool waitingLogged_ = false;
    bool waitingForSessionLogged_ = false;
    bool waitingForBridgeLogged_ = false;
    bool permissionRequested_ = false;
    bool deniedLogged_ = false;
    unsigned failures_ = 0;
    unsigned timelineFailures_ = 0;
    UInt64 nextAttemptNs_ = 0;
};

UInt32 BufferFramesFromEnvironment()
{
    if (const char* env = std::getenv("GOXLR_DEVICES_BUFFER_FRAMES")) {
        const long value = std::strtol(env, nullptr, 10);
        if (value >= 32 && value <= 4096) {
            return static_cast<UInt32>(value);
        }
    }
    return kDefaultBufferFrames;
}

} // namespace

int main()
{
    hal::UseHALNotificationThread();

    // All bridge state lives on this queue.
    dispatch_queue_t queue = dispatch_queue_create(GOXLR_DEVICES_ID ".helper", DISPATCH_QUEUE_SERIAL);
    static Bridge bridge(BufferFramesFromEnvironment(), queue);


    auto devicesAddress = hal::Address(kAudioHardwarePropertyDevices);
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &devicesAddress, queue,
        ^(UInt32, const AudioObjectPropertyAddress*) {
          bridge.RequestReconcile();
        });

    // After coreaudiod restarts every object ID is stale, so exit and let
    // launchd start a fresh process. This listener has its own queue so it
    // still runs if a HAL call on the bridge queue is stuck on the dead server.
    dispatch_queue_t restartQueue =
        dispatch_queue_create(GOXLR_DEVICES_ID ".restart", DISPATCH_QUEUE_SERIAL);
    auto restartAddress = hal::Address(kAudioHardwarePropertyServiceRestarted);
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &restartAddress, restartQueue,
        ^(UInt32, const AudioObjectPropertyAddress*) {
          os_log(Log(), "audio service restarted, exiting so launchd restarts the helper");
          std::_Exit(0);
        });

    // Fast user switching changes the console user.
    SCDynamicStoreRef store = SCDynamicStoreCreate(nullptr,
        CFSTR(GOXLR_DEVICES_ID ".helper"),
        [](SCDynamicStoreRef, CFArrayRef, void*) { bridge.RequestReconcile(); },
        nullptr);
    CFStringRef consoleUserKey = SCDynamicStoreKeyCreateConsoleUser(nullptr);
    CFArrayRef keys = CFArrayCreate(
        nullptr, reinterpret_cast<const void**>(&consoleUserKey), 1, &kCFTypeArrayCallBacks);
    SCDynamicStoreSetNotificationKeys(store, keys, nullptr);
    SCDynamicStoreSetDispatchQueue(store, queue);
    CFRelease(keys);
    CFRelease(consoleUserKey);

    // Safety net for anything the listeners miss.
    dispatch_source_t healthTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    dispatch_source_set_timer(healthTimer, DISPATCH_TIME_NOW, kHealthCheckIntervalNs, NSEC_PER_SEC / 2);
    dispatch_source_set_event_handler(healthTimer, ^{
      bridge.RequestReconcile();
    });
    dispatch_resume(healthTimer);

    std::signal(SIGTERM, SIG_IGN);
    dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, queue);
    dispatch_source_set_event_handler(term, ^{
      bridge.Stop();
      std::exit(0);
    });
    dispatch_resume(term);

    os_log(Log(), "helper started");
    dispatch_main();
}
