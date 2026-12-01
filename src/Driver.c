// Based on Apple's NullAudio AudioServerPlugIn sample. See licenses/Apple-NullAudio.txt.
#include <CoreAudio/AudioServerPlugIn.h>
#include <pthread.h>
#include <math.h>
#include "Transport.h"

enum { Plugin = kAudioObjectPlugInObject, Device = 2, Stream = 3, Volume = 4, Mute = 5, TimestampPeriod = 512 };
#define BUNDLE "org.rogeryeoh.trackpad-speaker.driver"

static AudioServerPlugInDriverInterface interface;
static AudioServerPlugInDriverInterface *interfacePointer = &interface;
static pthread_mutex_t clockLock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned int refs;
static _Atomic unsigned int streamActive = 1;
static _Atomic unsigned int clients;
static _Atomic float outputVolume = 0.55f;
static _Atomic unsigned int outputMute;
static const float minimumDB = -60;
static uint64_t hostAnchor;
static AudioServerPlugInHostRef audioHost;
static double ticksPerFrame;

void *TrackpadSpeaker_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    return CFEqual(type, kAudioServerPlugInTypeUUID) ? &interfacePointer : NULL;
}

static HRESULT query(void *driver, REFIID uuid, LPVOID *result) {
    if (driver != &interfacePointer || !result) return E_POINTER;
    *result = NULL;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    if (!requested) return E_OUTOFMEMORY;
    bool supported = CFEqual(requested, IUnknownUUID) ||
                     CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(requested);
    if (!supported) return E_NOINTERFACE;
    atomic_fetch_add(&refs, 1);
    *result = &interfacePointer;
    return S_OK;
}
static ULONG retainDriver(void *driver) {
    return driver == &interfacePointer ? atomic_fetch_add(&refs, 1) + 1 : 0;
}
static ULONG releaseDriver(void *driver) {
    return driver == &interfacePointer ? atomic_fetch_sub(&refs, 1) - 1 : 0;
}
static OSStatus initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
    if (driver != &interfacePointer || !host) return kAudioHardwareBadObjectError;
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    ticksPerFrame = (1e9 / Rate) * timebase.denom / timebase.numer;
    hostAnchor = mach_absolute_time();
    audioHost = host;
    startTransport(SERVICE, true);
    return noErr;
}
static OSStatus createDevice(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
                             const AudioServerPlugInClientInfo *client, AudioObjectID *device) {
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus destroyDevice(AudioServerPlugInDriverRef driver, AudioObjectID device) {
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus deviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                            const AudioServerPlugInClientInfo *client) {
    return driver == &interfacePointer && device == Device ? noErr : kAudioHardwareBadObjectError;
}
static OSStatus config(AudioServerPlugInDriverRef driver, AudioObjectID device,
                       UInt64 action, void *info) {
    return driver == &interfacePointer && device == Device ? noErr : kAudioHardwareBadObjectError;
}

static float clampVolume(float value) {
    return fmaxf(0, fminf(1, value));
}
static float volumeToDB(float volume) {
    return volume > 0.001f ? 20 * log10f(volume) : minimumDB;
}
static float dbToVolume(float decibels) {
    return decibels <= minimumDB ? 0 : decibels >= 0 ? 1 : powf(10, decibels / 20);
}

// Property shape and value share one implementation. A NULL output is a size query.
static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress *address,
                         UInt32 qualifierSize, const void *qualifier, UInt32 capacity,
                         UInt32 *size, void *output) {
    const bool control = object == Volume || object == Mute;
    if (object != Plugin && object != Device && object != Stream && !control)
        return kAudioHardwareBadObjectError;
    if (!address || !size) return kAudioHardwareIllegalOperationError;
    const bool global = address->mScope == kAudioObjectPropertyScopeGlobal;
    const bool outputScope = address->mScope == kAudioObjectPropertyScopeOutput;
    const bool inputScope = address->mScope == kAudioObjectPropertyScopeInput;
    if ((!global && (!outputScope && !inputScope)) || (!global && object != Device))
        return kAudioHardwareUnknownPropertyError;
    const AudioObjectPropertySelector selector = address->mSelector;
    if (address->mElement != kAudioObjectPropertyElementMain && selector != kAudioObjectPropertyElementName)
        return kAudioHardwareUnknownPropertyError;
    UInt32 scalar = 0;
    CFStringRef string = NULL;
    Float64 rate = Rate;
    AudioValueRange rateRange = { Rate, Rate };
    AudioStreamRangedDescription streamRange = { PCMFormat, { Rate, Rate } };
    const UInt32 stereo[] = { 1, 2 };
    const AudioChannelLayout layout = { .mChannelLayoutTag = kAudioChannelLayoutTag_Stereo };
    AudioValueRange dbRange = { minimumDB, 0 };
    float level = 0;
    const AudioObjectID owned[] = { Stream, Volume, Mute };
    const AudioObjectID controls[] = { Volume, Mute };
    AudioObjectID list = kAudioObjectUnknown;
    const void *data = &scalar;
    UInt32 length = sizeof(scalar);
    switch (selector) {
        case kAudioObjectPropertyBaseClass:
            scalar = object == Volume ? kAudioLevelControlClassID :
                     object == Mute ? kAudioBooleanControlClassID : kAudioObjectClassID;
            break;
        case kAudioObjectPropertyClass:
            switch (object) {
                case Plugin: scalar = kAudioPlugInClassID; break;
                case Device: scalar = kAudioDeviceClassID; break;
                case Stream: scalar = kAudioStreamClassID; break;
                case Volume: scalar = kAudioVolumeControlClassID; break;
                case Mute: scalar = kAudioMuteControlClassID; break;
            }
            break;
        case kAudioObjectPropertyOwner:
            scalar = object == Plugin ? kAudioObjectUnknown : object == Device ? Plugin : Device;
            break;
        case kAudioObjectPropertyOwnedObjects:
            if (object == Device && !inputScope) {
                data = owned; length = sizeof(owned); goto partialList;
            }
            list = object == Plugin ? Device : kAudioObjectUnknown;
            goto objectList;
        case kAudioObjectPropertyName:
            switch (object) {
                case Stream: string = CFSTR("Trackpad Speaker Output"); break;
                case Volume: string = CFSTR("Output Volume"); break;
                case Mute: string = CFSTR("Output Mute"); break;
                default: string = CFSTR(DEVICE_NAME); break;
            }
            break;
        case kAudioObjectPropertyManufacturer:
            string = CFSTR("Trackpad Speaker");
            break;
        case kAudioObjectPropertyElementName:
            string = address->mElement == 1 ? CFSTR("Left") : address->mElement == 2 ? CFSTR("Right") : CFSTR("Main");
            break;
        default:
            if (object == Plugin) {
                switch (selector) {
                    case kAudioPlugInPropertyBundleID: string = CFSTR(BUNDLE); break;
                    case kAudioPlugInPropertyDeviceList: list = Device; goto objectList;
                    case kAudioPlugInPropertyBoxList:
                    case kAudioPlugInPropertyClockDeviceList: length = 0; break;
                    case kAudioPlugInPropertyTranslateUIDToDevice:
                        if (output && qualifier && qualifierSize == sizeof(CFStringRef) &&
                            *(CFStringRef const *)qualifier &&
                            CFEqual(*(CFStringRef const *)qualifier, CFSTR(DEVICE_UID))) scalar = Device;
                        break;
                    default: return kAudioHardwareUnknownPropertyError;
                }
            } else if (object == Device) {
                switch (selector) {
                    case kAudioDevicePropertyDeviceUID: string = CFSTR(DEVICE_UID); break;
                    case kAudioDevicePropertyModelUID: string = CFSTR(BUNDLE ".model"); break;
                    case kAudioDevicePropertyTransportType: scalar = kAudioDeviceTransportTypeVirtual; break;
                    case kAudioDevicePropertyRelatedDevices: list = Device; goto objectList;
                    case kAudioDevicePropertyDeviceIsAlive: scalar = 1; break;
                    case kAudioDevicePropertyDeviceIsRunning: scalar = atomic_load(&clients) != 0; break;
                    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: scalar = outputScope; break;
                    case kAudioDevicePropertyClockDomain:
                    case kAudioDevicePropertyIsHidden:
                    case kAudioDevicePropertyLatency:
                    case kAudioDevicePropertySafetyOffset: break;
                    case kAudioDevicePropertyZeroTimeStampPeriod: scalar = TimestampPeriod; break;
                    case kAudioObjectPropertyControlList:
                        data = controls; length = inputScope ? 0 : sizeof(controls); goto partialList;
                    case kAudioDevicePropertyStreams:
                        list = inputScope ? kAudioObjectUnknown : Stream;
                        goto objectList;
                    case kAudioDevicePropertyNominalSampleRate: data = &rate; length = sizeof(rate); break;
                    case kAudioDevicePropertyAvailableNominalSampleRates:
                        data = &rateRange; length = sizeof(rateRange); break;
                    case kAudioDevicePropertyPreferredChannelsForStereo:
                        if (inputScope) return kAudioHardwareUnknownPropertyError;
                        data = stereo; length = sizeof(stereo); break;
                    case kAudioDevicePropertyPreferredChannelLayout:
                        if (inputScope) return kAudioHardwareUnknownPropertyError;
                        data = &layout; length = offsetof(AudioChannelLayout, mChannelDescriptions); break;
                    default: return kAudioHardwareUnknownPropertyError;
                }
            } else if (control) {
                switch (selector) {
                    case kAudioControlPropertyScope: scalar = kAudioObjectPropertyScopeOutput; break;
                    case kAudioControlPropertyElement: scalar = kAudioObjectPropertyElementMain; break;
                    case kAudioBooleanControlPropertyValue:
                        if (object != Mute) return kAudioHardwareUnknownPropertyError;
                        scalar = atomic_load(&outputMute);
                        break;
                    default:
                        if (object != Volume) return kAudioHardwareUnknownPropertyError;
                        data = &level; length = sizeof(level);
                        switch (selector) {
                            case kAudioLevelControlPropertyScalarValue: level = atomic_load(&outputVolume); break;
                            case kAudioLevelControlPropertyDecibelValue: level = volumeToDB(atomic_load(&outputVolume)); break;
                            case kAudioLevelControlPropertyDecibelRange: data = &dbRange; length = sizeof(dbRange); break;
                            case kAudioLevelControlPropertyConvertScalarToDecibels:
                            case kAudioLevelControlPropertyConvertDecibelsToScalar:
                                if (output && capacity >= length) {
                                    float input = *(const float *)output;
                                    if (!isfinite(input)) return kAudioHardwareIllegalOperationError;
                                    level = selector == kAudioLevelControlPropertyConvertScalarToDecibels ?
                                            volumeToDB(clampVolume(input)) : dbToVolume(input);
                                }
                                break;
                            default: return kAudioHardwareUnknownPropertyError;
                        }
                }
            } else {
                switch (selector) {
                    case kAudioStreamPropertyIsActive: scalar = atomic_load(&streamActive); break;
                    case kAudioStreamPropertyDirection:
                    case kAudioStreamPropertyLatency: break;
                    case kAudioStreamPropertyTerminalType: scalar = kAudioStreamTerminalTypeSpeaker; break;
                    case kAudioStreamPropertyStartingChannel: scalar = 1; break;
                    case kAudioStreamPropertyVirtualFormat:
                    case kAudioStreamPropertyPhysicalFormat:
                        data = &PCMFormat; length = sizeof(PCMFormat); break;
                    case kAudioStreamPropertyAvailableVirtualFormats:
                    case kAudioStreamPropertyAvailablePhysicalFormats:
                        data = &streamRange; length = sizeof(streamRange); break;
                    default: return kAudioHardwareUnknownPropertyError;
                }
            }
    }
    if (string) { data = &string; length = sizeof(string); }
    goto copy;
objectList:
    data = &list;
    length = list != kAudioObjectUnknown ? sizeof(list) : 0;
partialList:
    if (output && capacity < length) length = capacity / sizeof(AudioObjectID) * sizeof(AudioObjectID);
copy:
    if (output && capacity < length) return kAudioHardwareBadPropertySizeError;
    if (output && length) {
        if (string) CFRetain(string);
        memcpy(output, data, length);
    }
    *size = length;
    return noErr;
}

static Boolean has(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                   const AudioObjectPropertyAddress *address) {
    UInt32 size;
    return driver == &interfacePointer && property(object, address, 0, NULL, 0, &size, NULL) == noErr;
}
static OSStatus settable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                         const AudioObjectPropertyAddress *address, Boolean *result) {
    if (!has(driver, object, pid, address)) return kAudioHardwareUnknownPropertyError;
    const AudioObjectPropertySelector selector = address->mSelector;
    *result = (object == Stream && selector == kAudioStreamPropertyIsActive) ||
              (object == Mute && selector == kAudioBooleanControlPropertyValue) ||
              (object == Volume && (selector == kAudioLevelControlPropertyScalarValue ||
                                    selector == kAudioLevelControlPropertyDecibelValue));
    return noErr;
}
static OSStatus dataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                         const AudioObjectPropertyAddress *address, UInt32 qs, const void *q, UInt32 *size) {
    if (driver != &interfacePointer) return kAudioHardwareBadObjectError;
    return property(object, address, qs, q, 0, size, NULL);
}
static OSStatus get(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                    const AudioObjectPropertyAddress *address, UInt32 qs, const void *q,
                    UInt32 capacity, UInt32 *size, void *output) {
    if (driver != &interfacePointer) return kAudioHardwareBadObjectError;
    if (!output && capacity) return kAudioHardwareIllegalOperationError;
    return property(object, address, qs, q, capacity, size, output);
}
static OSStatus set(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                    const AudioObjectPropertyAddress *address, UInt32 qs, const void *q,
                    UInt32 size, const void *data) {
    Boolean writable;
    OSStatus error = settable(driver, object, pid, address, &writable);
    if (error || !writable) return error ? error : kAudioHardwareIllegalOperationError;
    if (!data || size != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
    if (object == Volume) {
        float value = *(const float *)data;
        if (!isfinite(value)) return kAudioHardwareIllegalOperationError;
        value = address->mSelector == kAudioLevelControlPropertyDecibelValue ?
                dbToVolume(value) : clampVolume(value);
        if (atomic_exchange(&outputVolume, value) != value) {
            const AudioObjectPropertyAddress changes[] = {
                { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain }
            };
            audioHost->PropertiesChanged(audioHost, Volume, 2, changes);
        }
    } else {
        unsigned value = *(const UInt32 *)data != 0;
        _Atomic unsigned int *state = object == Mute ? &outputMute : &streamActive;
        if (atomic_exchange(state, value) != value) {
            if (object == Stream && !value) resetTransport();
            audioHost->PropertiesChanged(audioHost, object, 1, address);
        }
    }
    return noErr;
}

static OSStatus start(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
    if (driver != &interfacePointer || device != Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&clockLock);
    unsigned count = atomic_load(&clients);
    if (!count) resetTransport();
    atomic_store(&clients, count + 1);
    pthread_mutex_unlock(&clockLock);
    return noErr;
}
static OSStatus stop(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
    if (driver != &interfacePointer || device != Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&clockLock);
    unsigned count = atomic_load(&clients);
    if (count) {
        atomic_store(&clients, count - 1);
        if (count == 1) resetTransport();
    }
    pthread_mutex_unlock(&clockLock);
    return count ? noErr : kAudioHardwareIllegalOperationError;
}
static OSStatus timestamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                          Float64 *sample, UInt64 *host, UInt64 *seed) {
    if (driver != &interfacePointer || device != Device) return kAudioHardwareBadObjectError;
    // This virtual clock runs continuously, including between clients.
    const double ticksPerPeriod = ticksPerFrame * TimestampPeriod;
    uint64_t periods = (mach_absolute_time() - hostAnchor) / ticksPerPeriod;
    *sample = (double)periods * TimestampPeriod;
    *host = hostAnchor + (uint64_t)(periods * ticksPerPeriod);
    *seed = 1;
    return noErr;
}
static OSStatus willIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                       UInt32 operation, Boolean *will, Boolean *inPlace) {
    if (driver != &interfacePointer || device != Device) return kAudioHardwareBadObjectError;
    if (will) *will = operation == kAudioServerPlugInIOOperationWriteMix;
    if (inPlace) *inPlace = true;
    return noErr;
}
static OSStatus ioBoundary(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                           UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) {
    return driver == &interfacePointer && device == Device ? noErr : kAudioHardwareBadObjectError;
}
static OSStatus doIO(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                     UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle,
                     void *main, void *secondary) {
    if (driver != &interfacePointer || device != Device || stream != Stream) return kAudioHardwareBadObjectError;
    if (op == kAudioServerPlugInIOOperationWriteMix && main && frames &&
        atomic_load_explicit(&streamActive, memory_order_relaxed)) submitPCM(main, frames);
    return noErr;
}
static AudioServerPlugInDriverInterface interface = {
    NULL, query, retainDriver, releaseDriver, initialize,
    createDevice, destroyDevice, deviceClient, deviceClient, config, config,
    has, settable, dataSize, get, set,
    start, stop, timestamp, willIO, ioBoundary, doIO, ioBoundary
};
