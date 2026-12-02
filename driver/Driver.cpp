// GoXLR Devices audio server plug-in.
//
// Publishes one standalone audio device per GoXLR channel pair, plus a hidden
// bridge device. The helper process connects the bridge to the real GoXLR;
// this plug-in only moves samples between the bridge and the user-facing
// devices.
//
// All devices share one clock, so a sample time means the same instant on
// every device and the ring buffers can be indexed by sample time directly.

#include "Protocol.h"

#include <aspl/Driver.hpp>

#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <os/log.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

using namespace goxlr;

constexpr UInt32 kZeroTimeStampPeriod = 16384;
constexpr UInt64 kRingFrames = 16384;
constexpr UInt32 kClockDomain = 'GOXL';
constexpr int64_t kUnpublishDelayNs = 2 * NSEC_PER_SEC;
constexpr const char* kManufacturer = "GoXLR Devices";

os_log_t Log()
{
    static os_log_t log = os_log_create(kLogSubsystem, "driver");
    return log;
}

// The clock shared by every device in the plug-in: a linear map from plug-in
// sample time to host time, host = hostAtZero + sampleTime * ticksPerFrame.
//
// It starts at the nominal rate against the host clock. Once the helper is
// running it sends the GoXLR's timeline several times a second, and from then
// on the map follows that timeline exactly, offset by a constant number of
// frames. The devices therefore run at the GoXLR's real rate and the helper's
// aggregate needs no drift compensation.
class SharedClock
{
public:
    struct State
    {
        UInt32 acquisitions; // 0 until the clock has locked to the GoXLR
        Float64 rateScalar;  // current rate relative to nominal
    };

    SharedClock()
    {
        mach_timebase_info_data_t timebase;
        mach_timebase_info(&timebase);
        nominalTicksPerFrame_ =
            1.0e9 * Float64(timebase.denom) / Float64(timebase.numer) / kSampleRate;
        map_.Set(Map{Float64(mach_absolute_time()), nominalTicksPerFrame_});
    }

    // Realtime-safe.
    void GetZeroTimeStamp(Float64* sampleTime, UInt64* hostTime)
    {
        const Map map = map_.Get();
        const UInt64 now = mach_absolute_time();
        const Float64 frames = (Float64(now) - map.hostAtZero) / map.ticksPerFrame;
        int64_t period = frames > 0 ? int64_t(frames / kZeroTimeStampPeriod) : 0;

        // Never step backwards, even if a timeline update lands right on a
        // period boundary.
        int64_t last = lastPeriod_.load(std::memory_order_relaxed);
        while (period > last &&
               !lastPeriod_.compare_exchange_weak(last, period, std::memory_order_relaxed)) {
        }
        period = std::max(period, last);

        // If a correction moved the map back across a period boundary, the
        // held period's host time can land a little in the future; the HAL
        // expects the latest zero timestamp to be in the past.
        *sampleTime = Float64(period) * kZeroTimeStampPeriod;
        *hostTime = std::min(UInt64(map.hostAtZero + *sampleTime * map.ticksPerFrame), now);
    }

    void ApplyGoXLRTimeline(const Timeline& goxlr)
    {
        // The property can be set by any process, so reject anything that
        // isn't a plausible reading of the GoXLR's clock taken just now.
        const Float64 now = Float64(mach_absolute_time());
        const Float64 tenSeconds = 10 * kSampleRate * nominalTicksPerFrame_;
        if (!(goxlr.rateScalar > 0.99 && goxlr.rateScalar < 1.01) || !(goxlr.sampleTime >= 0) ||
            !(std::abs(goxlr.hostTime - now) < tenSeconds)) {
            return;
        }
        std::lock_guard<std::mutex> lock(writerMutex_);

        const Map current = map_.Get();
        const Float64 goxlrTicksPerFrame = nominalTicksPerFrame_ * goxlr.rateScalar;

        // Where the current map puts the GoXLR's host time, in plug-in frames.
        const Float64 currentFrames = (goxlr.hostTime - current.hostAtZero) / current.ticksPerFrame;

        if (acquisitions_ > 0) {
            // Same GoXLR timeline as before: keep the offset and follow it.
            const Map next{goxlr.hostTime + (offset_ - goxlr.sampleTime) * goxlrTicksPerFrame,
                goxlrTicksPerFrame};
            const Float64 nextFrames = (goxlr.hostTime - next.hostAtZero) / next.ticksPerFrame;
            if (std::abs(nextFrames - currentFrames) <= kMaxStepFrames) {
                map_.Set(next);
                return;
            }
            // The GoXLR's sample numbering jumped, which happens when the
            // helper restarts its IO. Re-anchor without moving our timeline.
            os_log(Log(), "GoXLR timeline jumped by %.0f frames, re-anchoring",
                nextFrames - currentFrames);
        }

        offset_ = goxlr.sampleTime - currentFrames;
        map_.Set(Map{goxlr.hostTime - currentFrames * goxlrTicksPerFrame, goxlrTicksPerFrame});
        acquisitions_++;
        os_log(Log(), "clock locked to GoXLR, rate %.8f", goxlr.rateScalar);
    }

    State GetState() const
    {
        std::lock_guard<std::mutex> lock(writerMutex_);
        return {acquisitions_, map_.Get().ticksPerFrame / nominalTicksPerFrame_};
    }

private:
    struct Map
    {
        Float64 hostAtZero;
        Float64 ticksPerFrame;
    };

    // A timeline update that would move the clock by more than this is
    // treated as a new GoXLR timeline rather than a correction.
    static constexpr Float64 kMaxStepFrames = 32;

    Float64 nominalTicksPerFrame_ = 0;
    aspl::DoubleBuffer<Map> map_;
    std::atomic<int64_t> lastPeriod_ = 0;

    mutable std::mutex writerMutex_;
    Float64 offset_ = 0; // GoXLR sample time minus plug-in sample time
    UInt32 acquisitions_ = 0;
};

SharedClock& Clock()
{
    static SharedClock clock;
    return clock;
}

// Stereo ring buffer indexed by absolute sample time.
class Ring
{
public:
    Ring()
        : data_(kRingFrames * kPairChannels, 0.0f)
    {
    }

    void Clear()
    {
        std::fill(data_.begin(), data_.end(), 0.0f);
        writtenUpTo_.store(0, std::memory_order_release);
    }

    // Copies interleaved frames in. `stride` is the channel count of `src`
    // and `offset` the first channel of this pair within it.
    void Write(Float64 sampleTime,
        const Float32* src,
        UInt32 frames,
        UInt32 stride = kPairChannels,
        UInt32 offset = 0)
    {
        ForEachSpan(sampleTime, frames, [&](Float32* slots, UInt32 done, UInt32 count) {
            Copy(slots, kPairChannels, 0, src + done * stride, stride, offset, count);
        });
        const Float64 end = sampleTime + frames;
        if (end > writtenUpTo_.load(std::memory_order_relaxed)) {
            writtenUpTo_.store(end, std::memory_order_release);
        }
    }

    // Like Read, but only returns frames the writer has written within the
    // last ring length; anything else is silence. Used where several readers
    // share the ring, so it can't be consumed: without this, a writer that
    // stops while readers continue would have them hear the ring's old
    // contents come round again.
    void ReadWritten(Float64 sampleTime, Float32* dst, UInt32 frames)
    {
        const Float64 end = writtenUpTo_.load(std::memory_order_acquire);
        const Float64 begin = std::max(0.0, end - Float64(kRingFrames));
        const Float64 from = std::clamp(sampleTime, begin, end);
        const Float64 to = std::clamp(sampleTime + frames, begin, end);
        const UInt32 lead = UInt32(from - sampleTime);
        const UInt32 valid = UInt32(to - from);
        std::memset(dst, 0, frames * kPairChannels * sizeof(Float32));
        if (valid > 0) {
            Read(from, dst + lead * kPairChannels, valid);
        }
    }

    // Copies frames out into an interleaved buffer. With `consume` set the
    // slots are zeroed after reading, so a writer that stops leaves silence
    // rather than a repeating buffer.
    void Read(Float64 sampleTime,
        Float32* dst,
        UInt32 frames,
        UInt32 stride = kPairChannels,
        UInt32 offset = 0,
        bool consume = false)
    {
        ForEachSpan(sampleTime, frames, [&](Float32* slots, UInt32 done, UInt32 count) {
            Copy(dst + done * stride, stride, offset, slots, kPairChannels, 0, count);
            if (consume) {
                std::memset(slots, 0, count * kPairChannels * sizeof(Float32));
            }
        });
    }

private:
    // Calls `fn(slots, framesDone, count)` for the one or two contiguous runs
    // of ring slots that cover `frames` frames from `sampleTime`.
    template <typename Fn>
    void ForEachSpan(Float64 sampleTime, UInt32 frames, Fn fn)
    {
        UInt64 index = UInt64(sampleTime) % kRingFrames;
        UInt32 done = 0;
        while (done < frames) {
            const UInt32 count = UInt32(std::min<UInt64>(frames - done, kRingFrames - index));
            fn(&data_[index * kPairChannels], done, count);
            done += count;
            index = 0;
        }
    }

    // Copies one stereo pair per frame between interleaved buffers.
    static void Copy(Float32* dst,
        UInt32 dstStride,
        UInt32 dstOffset,
        const Float32* src,
        UInt32 srcStride,
        UInt32 srcOffset,
        UInt32 frames)
    {
        if (dstStride == kPairChannels && srcStride == kPairChannels) {
            std::memcpy(dst, src, frames * kPairChannels * sizeof(Float32));
            return;
        }
        for (UInt32 f = 0; f < frames; f++) {
            dst[f * dstStride + dstOffset] = src[f * srcStride + srcOffset];
            dst[f * dstStride + dstOffset + 1] = src[f * srcStride + srcOffset + 1];
        }
    }

    std::vector<Float32> data_;
    std::atomic<Float64> writtenUpTo_ = 0; // end of the newest written frame
};

struct ChannelPair
{
    const char* name;
    const char* slug;
};

// GoXLR output channels 1-10, in order. Pair i is bridge input channels
// 2i and 2i+1.
constexpr std::array<ChannelPair, 5> kOutputPairs = {{
    {"System", "system"},
    {"Game", "game"},
    {"Chat", "chat"},
    {"Music", "music"},
    {"Sample", "sample"},
}};

// GoXLR input channels 1-6, in order. Pair i is bridge output channels 2i
// and 2i+1.
constexpr std::array<ChannelPair, 3> kInputPairs = {{
    {"Broadcast-Mix", "broadcast-mix"},
    {"Chat Mic", "chat-mic"},
    {"Sampler", "sampler"},
}};

class ClockedDevice : public aspl::Device
{
public:
    using aspl::Device::Device;

protected:
    OSStatus GetZeroTimeStampImpl(UInt32 clientID,
        Float64* outSampleTime,
        UInt64* outHostTime,
        UInt64* outSeed) override
    {
        Clock().GetZeroTimeStamp(outSampleTime, outHostTime);
        *outSeed = 1;
        return kAudioHardwareNoError;
    }

    // Only ReadInput and WriteMix do any work here; declining the processing
    // stages saves the HAL a call per cycle on every device.
    OSStatus WillDoIOOperationImpl(UInt32 clientID,
        UInt32 operationID,
        Boolean* outWillDo,
        Boolean* outWillDoInPlace) override
    {
        const OSStatus status =
            aspl::Device::WillDoIOOperationImpl(clientID, operationID, outWillDo, outWillDoInPlace);
        if (operationID == kAudioServerPlugInIOOperationProcessInput ||
            operationID == kAudioServerPlugInIOOperationProcessMix) {
            *outWillDo = false;
        }
        return status;
    }
};

// IO for a user-facing device: apps write into the ring (playback devices)
// or read from it (recording devices). Each device has one direction, so
// only one of the two callbacks ever runs.
class PairHandler : public aspl::IORequestHandler
{
public:
    explicit PairHandler(std::shared_ptr<Ring> ring)
        : ring_(std::move(ring))
    {
    }

    void OnWriteMixedOutput(const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        const void* bytes,
        UInt32 bytesCount) override
    {
        ring_->Write(timestamp, static_cast<const Float32*>(bytes), Frames(bytesCount));
    }

    void OnReadClientInput(const std::shared_ptr<aspl::Client>& client,
        const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        void* bytes,
        UInt32 bytesCount) override
    {
        ring_->ReadWritten(timestamp, static_cast<Float32*>(bytes), Frames(bytesCount));
    }

private:
    static UInt32 Frames(UInt32 bytes)
    {
        return bytes / (sizeof(Float32) * kPairChannels);
    }

    std::shared_ptr<Ring> ring_;
};

// Decides whether the user-facing devices exist. They exist while the bridge
// is running and the helper reports the GoXLR as connected. When the GoXLR is
// unplugged they go at once; when the bridge stops for another reason
// (usually a helper restart) they go only if it stays stopped for a moment,
// so a quick restart doesn't make them disappear.
//
// All state is confined to queue_.
class Publisher
{
public:
    Publisher(std::shared_ptr<aspl::Plugin> plugin,
        std::vector<std::shared_ptr<aspl::Device>> devices)
        : plugin_(std::move(plugin))
        , devices_(std::move(devices))
        , queue_(dispatch_queue_create(GOXLR_DEVICES_ID ".publisher", DISPATCH_QUEUE_SERIAL))
        , removalTimer_(dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue_))
    {
        dispatch_source_set_timer(removalTimer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        dispatch_source_set_event_handler(removalTimer_, ^{
          DisarmRemovalTimer();
          if (!running_) {
              Remove("bridge stopped");
          }
        });
        dispatch_resume(removalTimer_);
    }

    void SetBridgeRunning(bool running)
    {
        dispatch_async(queue_, ^{
          running_ = running;
          Update();
        });
    }

    void SetGoXLRPresent(bool present)
    {
        presentSnapshot_.store(present);
        dispatch_async(queue_, ^{
          present_ = present;
          Update();
        });
    }

    bool GoXLRPresent() const
    {
        return presentSnapshot_.load();
    }

private:
    void Update()
    {
        if (running_ && present_) {
            DisarmRemovalTimer();
            Add();
        } else if (!present_) {
            DisarmRemovalTimer();
            Remove("GoXLR disconnected");
        } else {
            dispatch_source_set_timer(removalTimer_,
                dispatch_time(DISPATCH_TIME_NOW, kUnpublishDelayNs),
                DISPATCH_TIME_FOREVER,
                NSEC_PER_SEC / 10);
        }
    }

    void DisarmRemovalTimer()
    {
        dispatch_source_set_timer(removalTimer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    }

    void Add()
    {
        bool changed = false;
        for (auto& device : devices_) {
            if (!plugin_->HasDevice(device)) {
                plugin_->AddDevice(device);
                changed = true;
            }
        }
        if (changed) {
            os_log(Log(), "devices published");
        }
    }

    void Remove(const char* reason)
    {
        bool changed = false;
        for (auto& device : devices_) {
            if (plugin_->HasDevice(device)) {
                plugin_->RemoveDevice(device);
                changed = true;
            }
        }
        if (changed) {
            os_log(Log(), "%{public}s, devices removed", reason);
        }
    }

    std::shared_ptr<aspl::Plugin> plugin_;
    std::vector<std::shared_ptr<aspl::Device>> devices_;
    dispatch_queue_t queue_;
    dispatch_source_t removalTimer_;
    bool running_ = false;
    bool present_ = true;
    std::atomic<bool> presentSnapshot_ = true;
};

class BridgeHandler
    : public aspl::ControlRequestHandler
    , public aspl::IORequestHandler
{
public:
    BridgeHandler(std::vector<std::shared_ptr<Ring>> playbackRings,
        std::vector<std::shared_ptr<Ring>> recordingRings,
        std::shared_ptr<Publisher> publisher)
        : playbackRings_(std::move(playbackRings))
        , recordingRings_(std::move(recordingRings))
        , publisher_(std::move(publisher))
    {
    }

    OSStatus OnStartIO() override
    {
        // Samples left from an earlier session would otherwise come back
        // when the ring index wraps around to them. Recording rings were
        // cleared when IO last stopped.
        for (auto& ring : playbackRings_) {
            ring->Clear();
        }
        publisher_->SetBridgeRunning(true);
        return kAudioHardwareNoError;
    }

    void OnStopIO() override
    {
        for (auto& ring : recordingRings_) {
            ring->Clear();
        }
        publisher_->SetBridgeRunning(false);
    }

    // Bridge input: hand the helper everything apps have played.
    void OnReadClientInput(const std::shared_ptr<aspl::Client>& client,
        const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        void* bytes,
        UInt32 bytesCount) override
    {
        const UInt32 frames = bytesCount / (sizeof(Float32) * kBridgeInputChannels);
        auto* out = static_cast<Float32*>(bytes);
        for (UInt32 i = 0; i < playbackRings_.size(); i++) {
            playbackRings_[i]->Read(
                timestamp, out, frames, kBridgeInputChannels, i * kPairChannels, true);
        }
    }

    // Bridge output: the helper hands over what the GoXLR recorded.
    void OnWriteMixedOutput(const std::shared_ptr<aspl::Stream>& stream,
        Float64 zeroTimestamp,
        Float64 timestamp,
        const void* bytes,
        UInt32 bytesCount) override
    {
        const UInt32 frames = bytesCount / (sizeof(Float32) * kBridgeOutputChannels);
        const auto* in = static_cast<const Float32*>(bytes);
        for (UInt32 i = 0; i < recordingRings_.size(); i++) {
            recordingRings_[i]->Write(timestamp, in, frames, kBridgeOutputChannels, i * kPairChannels);
        }
    }

private:
    std::vector<std::shared_ptr<Ring>> playbackRings_;
    std::vector<std::shared_ptr<Ring>> recordingRings_;
    std::shared_ptr<Publisher> publisher_;
};

aspl::DeviceParameters Parameters(const std::string& name, const std::string& uid)
{
    aspl::DeviceParameters params;
    params.Name = name;
    params.Manufacturer = kManufacturer;
    params.DeviceUID = uid;
    params.ModelUID = GOXLR_DEVICES_ID;
    params.SampleRate = kSampleRate;
    params.ZeroTimeStampPeriod = kZeroTimeStampPeriod;
    params.ClockDomain = kClockDomain;
    params.EnableMixing = true;
    return params;
}

void AddStream(aspl::Device& device, aspl::Direction direction, UInt32 channels)
{
    aspl::StreamParameters params;
    params.Direction = direction;
    params.StartingChannel = 1;
    FillOutASBDForLPCM(params.Format, kSampleRate, channels, 32, 32, true, false);
    device.AddStreamAsync(params);
}

CFPropertyListRef GetClockState()
{
    const auto state = Clock().GetState();
    const int acquisitions = int(state.acquisitions);
    CFNumberRef acquisitionsNumber = CFNumberCreate(nullptr, kCFNumberIntType, &acquisitions);
    CFNumberRef rateNumber = CFNumberCreate(nullptr, kCFNumberFloat64Type, &state.rateScalar);
    const void* keys[] = {CFSTR(GOXLR_CLOCK_ACQUISITIONS_KEY), CFSTR(GOXLR_CLOCK_RATE_KEY)};
    const void* values[] = {acquisitionsNumber, rateNumber};
    CFDictionaryRef dict = CFDictionaryCreate(
        nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(acquisitionsNumber);
    CFRelease(rateNumber);
    return dict;
}

std::shared_ptr<aspl::Driver> CreateDriver()
{
    // Anchor the shared clock before any device can ask for a timestamp, so
    // sample times are never negative.
    Clock();

    auto context = std::make_shared<aspl::Context>(
        std::make_shared<aspl::Tracer>(aspl::Tracer::Mode::Noop));
    auto plugin = std::make_shared<aspl::Plugin>(context);

    std::vector<std::shared_ptr<aspl::Device>> userDevices;
    auto addPairDevice = [&](const ChannelPair& pair, aspl::Direction direction) {
        auto ring = std::make_shared<Ring>();
        auto device = std::make_shared<ClockedDevice>(
            context, Parameters(pair.name, std::string(kUIDPrefix) + pair.slug));
        AddStream(*device, direction, kPairChannels);
        device->SetIOHandler(std::make_shared<PairHandler>(ring));
        userDevices.push_back(device);
        return ring;
    };

    std::vector<std::shared_ptr<Ring>> playbackRings;
    for (const auto& pair : kOutputPairs) {
        playbackRings.push_back(addPairDevice(pair, aspl::Direction::Output));
    }
    std::vector<std::shared_ptr<Ring>> recordingRings;
    for (const auto& pair : kInputPairs) {
        recordingRings.push_back(addPairDevice(pair, aspl::Direction::Input));
    }

    auto bridgeParams = Parameters("GoXLR Devices Bridge", kBridgeUID);
    bridgeParams.ChannelCount = kBridgeInputChannels;
    bridgeParams.CanBeDefault = false;
    bridgeParams.CanBeDefaultForSystemSounds = false;
    auto bridge = std::make_shared<ClockedDevice>(context, bridgeParams);
    AddStream(*bridge, aspl::Direction::Input, kBridgeInputChannels);
    AddStream(*bridge, aspl::Direction::Output, kBridgeOutputChannels);
    bridge->SetIsHidden(true);

    auto publisher = std::make_shared<Publisher>(plugin, userDevices);
    auto bridgeHandler = std::make_shared<BridgeHandler>(playbackRings, recordingRings, publisher);
    bridge->SetControlHandler(bridgeHandler);
    bridge->SetIOHandler(bridgeHandler);

    bridge->RegisterCustomProperty(kTimelineProperty,
        std::function<CFPropertyListRef()>(GetClockState),
        std::function<void(CFPropertyListRef)>([](CFPropertyListRef value) {
            Timeline timeline;
            if (DecodeTimeline(value, timeline)) {
                Clock().ApplyGoXLRTimeline(timeline);
            }
        }));
    bridge->RegisterCustomProperty(kPresentProperty,
        std::function<CFPropertyListRef()>([publisher] {
            const int present = publisher->GoXLRPresent() ? 1 : 0;
            return static_cast<CFPropertyListRef>(
                CFNumberCreate(nullptr, kCFNumberIntType, &present));
        }),
        std::function<void(CFPropertyListRef)>([publisher](CFPropertyListRef value) {
            int present = 1;
            if (value != nullptr && CFGetTypeID(value) == CFNumberGetTypeID()) {
                CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberIntType, &present);
            }
            publisher->SetGoXLRPresent(present != 0);
        }));

    plugin->AddDevice(bridge);

    os_log(Log(), "plug-in loaded");
    return std::make_shared<aspl::Driver>(context, plugin);
}

} // namespace

extern "C" void* GoXLRDevicesEntryPoint(CFAllocatorRef allocator, CFUUIDRef typeUUID)
{
    if (!CFEqual(typeUUID, kAudioServerPlugInTypeUUID)) {
        return nullptr;
    }

    static std::shared_ptr<aspl::Driver> driver = CreateDriver();
    return driver->GetReference();
}
