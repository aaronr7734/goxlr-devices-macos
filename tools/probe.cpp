// Diagnostic tool for GoXLR Devices.

#include "HAL.h"
#include "Protocol.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using namespace goxlr;

constexpr const char* kUsage =
    "usage:\n"
    "  probe info                          show the bridge, its clock and the published devices\n"
    "  probe record <uid> <secs> <file>    record every input channel of a device as raw\n"
    "                                      interleaved float32\n"
    "  probe tone <uid> <secs> <hz> <dbfs> play a sine on every output channel of a device\n";

void Describe(AudioObjectID device)
{
    std::printf("  id=%u name=\"%s\" uid=%s hidden=%u in=%u out=%u\n",
        device,
        hal::GetString(device, kAudioObjectPropertyName).c_str(),
        hal::GetString(device, kAudioDevicePropertyDeviceUID).c_str(),
        hal::GetUInt(device, kAudioDevicePropertyIsHidden),
        hal::ChannelCount(device, kAudioObjectPropertyScopeInput),
        hal::ChannelCount(device, kAudioObjectPropertyScopeOutput));
}

void DescribeClock(AudioObjectID bridge)
{
    CFTypeRef state = hal::GetCFProperty(bridge, kTimelineProperty);
    if (state == nullptr || CFGetTypeID(state) != CFDictionaryGetTypeID()) {
        std::printf("  clock: unavailable\n");
        if (state) {
            CFRelease(state);
        }
        return;
    }
    auto dict = static_cast<CFDictionaryRef>(state);
    auto number = [&](CFStringRef key, CFNumberType type, void* out) {
        CFTypeRef value = CFDictionaryGetValue(dict, key);
        if (value != nullptr && CFGetTypeID(value) == CFNumberGetTypeID()) {
            CFNumberGetValue(static_cast<CFNumberRef>(value), type, out);
        }
    };
    int acquisitions = 0;
    double rate = 0;
    number(CFSTR(GOXLR_CLOCK_ACQUISITIONS_KEY), kCFNumberIntType, &acquisitions);
    number(CFSTR(GOXLR_CLOCK_RATE_KEY), kCFNumberFloat64Type, &rate);
    std::printf("  clock: %s, rate %.8f (%+.2f ppm), acquisitions %d\n",
        acquisitions > 0 ? "locked to GoXLR" : "not locked",
        rate,
        (rate - 1.0) * 1e6,
        acquisitions);
    CFRelease(state);
}

int Info()
{
    std::printf("bridge:\n");
    const AudioObjectID bridge = hal::DeviceForUID(kBridgeUID);
    if (bridge == kAudioObjectUnknown) {
        std::printf("  not found\n");
    } else {
        Describe(bridge);
        DescribeClock(bridge);
    }

    std::printf("published devices:\n");
    for (AudioObjectID device : hal::AllDevices()) {
        if (hal::GetString(device, kAudioDevicePropertyDeviceUID).rfind(kUIDPrefix, 0) == 0) {
            Describe(device);
        }
    }
    return 0;
}

// Runs `proc` on the device with the given UID for `seconds`.
int RunIOProc(const char* uid, AudioDeviceIOProc proc, void* context, int seconds)
{
    const AudioObjectID device = hal::DeviceForUID(uid);
    if (device == kAudioObjectUnknown) {
        std::fprintf(stderr, "device not found: %s\n", uid);
        return 1;
    }
    AudioDeviceIOProcID procID = nullptr;
    OSStatus status = AudioDeviceCreateIOProcID(device, proc, context, &procID);
    if (status == noErr) {
        status = AudioDeviceStart(device, procID);
        if (status == noErr) {
            sleep(seconds);
            AudioDeviceStop(device, procID);
        }
        AudioDeviceDestroyIOProcID(device, procID);
    }
    if (status != noErr) {
        std::fprintf(stderr, "IO on %s failed: %d\n", uid, int(status));
        return 1;
    }
    return 0;
}

struct Recording
{
    std::vector<Float32> samples;
    std::atomic<size_t> used{0};
    UInt32 channels = 0;
};

// Interleaves every input buffer into one frame layout.
OSStatus RecordProc(AudioObjectID,
    const AudioTimeStamp*,
    const AudioBufferList* input,
    const AudioTimeStamp*,
    AudioBufferList*,
    const AudioTimeStamp*,
    void* context)
{
    auto* rec = static_cast<Recording*>(context);
    if (input->mNumberBuffers == 0 || !input->mBuffers[0].mData ||
        input->mBuffers[0].mNumberChannels == 0) {
        return noErr;
    }
    const UInt32 frames =
        input->mBuffers[0].mDataByteSize / (sizeof(Float32) * input->mBuffers[0].mNumberChannels);
    const size_t start = rec->used.load();
    if (start + size_t(frames) * rec->channels > rec->samples.size()) {
        return noErr;
    }
    Float32* out = &rec->samples[start];
    for (UInt32 f = 0; f < frames; f++) {
        for (UInt32 b = 0; b < input->mNumberBuffers; b++) {
            const auto& buf = input->mBuffers[b];
            const auto* data = static_cast<const Float32*>(buf.mData);
            for (UInt32 c = 0; c < buf.mNumberChannels; c++) {
                *out++ = data ? data[f * buf.mNumberChannels + c] : 0.0f;
            }
        }
    }
    rec->used.store(start + size_t(frames) * rec->channels);
    return noErr;
}

int Record(const char* uid, int seconds, const char* path)
{
    Recording rec;
    rec.channels = hal::ChannelCount(hal::DeviceForUID(uid), kAudioObjectPropertyScopeInput);
    if (rec.channels == 0) {
        std::fprintf(stderr, "%s has no input channels\n", uid);
        return 1;
    }
    rec.samples.resize(size_t(kSampleRate) * (seconds + 1) * rec.channels);
    if (int result = RunIOProc(uid, RecordProc, &rec, seconds)) {
        return result;
    }
    FILE* file = std::fopen(path, "wb");
    if (file == nullptr) {
        std::perror(path);
        return 1;
    }
    std::fwrite(rec.samples.data(), sizeof(Float32), rec.used.load(), file);
    std::fclose(file);
    std::printf("channels=%u frames=%zu\n", rec.channels, rec.used.load() / rec.channels);
    return 0;
}

struct Tone
{
    double phase = 0;
    double step = 0;
    float amplitude = 0;
};

OSStatus ToneProc(AudioObjectID,
    const AudioTimeStamp*,
    const AudioBufferList*,
    const AudioTimeStamp*,
    AudioBufferList* output,
    const AudioTimeStamp*,
    void* context)
{
    auto* tone = static_cast<Tone*>(context);
    if (output->mNumberBuffers == 0 || output->mBuffers[0].mNumberChannels == 0) {
        return noErr;
    }
    const auto& first = output->mBuffers[0];
    const UInt32 frames = first.mDataByteSize / (sizeof(Float32) * first.mNumberChannels);
    for (UInt32 f = 0; f < frames; f++) {
        const float value = tone->amplitude * float(std::sin(tone->phase));
        tone->phase += tone->step;
        for (UInt32 b = 0; b < output->mNumberBuffers; b++) {
            auto& buf = output->mBuffers[b];
            auto* data = static_cast<Float32*>(buf.mData);
            for (UInt32 c = 0; c < buf.mNumberChannels; c++) {
                data[f * buf.mNumberChannels + c] = value;
            }
        }
    }
    return noErr;
}

int PlayTone(const char* uid, int seconds, double hz, double dbfs)
{
    if (hal::ChannelCount(hal::DeviceForUID(uid), kAudioObjectPropertyScopeOutput) == 0) {
        std::fprintf(stderr, "%s has no output channels\n", uid);
        return 1;
    }
    Tone tone;
    tone.step = 2.0 * M_PI * hz / kSampleRate;
    tone.amplitude = float(std::pow(10.0, dbfs / 20.0));
    return RunIOProc(uid, ToneProc, &tone, seconds);
}

} // namespace

int main(int argc, char** argv)
{
    hal::UseHALNotificationThread();

    const std::string command = argc >= 2 ? argv[1] : "";
    if (command == "info") {
        return Info();
    }
    if (command == "record" && argc >= 5) {
        return Record(argv[2], std::atoi(argv[3]), argv[4]);
    }
    if (command == "tone" && argc >= 6) {
        return PlayTone(argv[2], std::atoi(argv[3]), std::atof(argv[4]), std::atof(argv[5]));
    }
    std::fputs(kUsage, stderr);
    return 2;
}
