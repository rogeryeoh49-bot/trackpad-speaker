// MultitouchSupport ABI and waveform dictionary adapted from NoSpeaker.
// Copyright (c) 2026 Cody Collier. See licenses/NoSpeaker-MIT.txt.
#include "Haptics.h"
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>

static void *framework;
static CFTypeRef motor;
static CFTypeRef (*makeActuation)(CFDictionaryRef, int32_t);
static int32_t (*actuate)(CFTypeRef, CFTypeRef, uint32_t, float, float);
static int32_t (*closeActuator)(CFTypeRef);

void closeMotor(void) {
    if (motor) {
        closeActuator(motor);
        CFRelease(motor);
        motor = NULL;
    }
    if (framework) {
        dlclose(framework);
        framework = NULL;
    }
}

bool openMotor(void) {
    framework = dlopen("/System/Library/PrivateFrameworks/MultitouchSupport.framework/MultitouchSupport",
                       RTLD_NOW | RTLD_LOCAL);
    if (!framework) {
        fprintf(stderr, "Motor: MultitouchSupport unavailable: %s\n", dlerror());
        return false;
    }
    CFArrayRef (*listDevices)(void);
    bool (*builtIn)(const void *);
    int32_t (*deviceID)(const void *, uint64_t *);
    CFTypeRef (*createActuator)(uint64_t);
    int32_t (*openActuator)(CFTypeRef);
    const char *missing = NULL;
#define RESOLVE(variable, name) \
    do { variable = (__typeof__(variable))dlsym(framework, name); if (!variable) missing = name; } while (0)
    RESOLVE(listDevices, "MTDeviceCreateList");
    RESOLVE(builtIn, "MTDeviceIsBuiltIn");
    RESOLVE(deviceID, "MTDeviceGetDeviceID");
    RESOLVE(createActuator, "MTActuatorCreateFromDeviceID");
    RESOLVE(openActuator, "MTActuatorOpen");
    RESOLVE(closeActuator, "MTActuatorClose");
    RESOLVE(makeActuation, "MTActuationCreateFromDictionary");
    RESOLVE(actuate, "MTActuationActuate");
#undef RESOLVE
    if (missing) {
        fprintf(stderr, "Motor: required private symbol missing: %s\n", missing);
        closeMotor();
        return false;
    }

    bool found = false;
    CFArrayRef devices = listDevices();
    if (devices) {
        for (CFIndex i = 0; i < CFArrayGetCount(devices); ++i) {
            const void *device = CFArrayGetValueAtIndex(devices, i);
            if (!builtIn(device)) continue;
            found = true;
            uint64_t identifier;
            const int32_t idError = deviceID(device, &identifier);
            if (idError) {
                fprintf(stderr, "Motor: built-in device ID failed (0x%08x).\n", (unsigned)idError);
                continue;
            }
            CFTypeRef candidate = createActuator(identifier);
            if (!candidate) {
                fprintf(stderr, "Motor: built-in device %llu has no available actuator.\n", identifier);
                continue;
            }
            int32_t status = openActuator(candidate);
            if (!status) {
                motor = candidate;
                fprintf(stderr, "Motor: opened built-in trackpad %llu.\n", identifier);
                break;
            }
            fprintf(stderr, "Motor: MTActuatorOpen failed (0x%08x) for built-in device %llu.\n",
                    (unsigned)status, identifier);
            CFRelease(candidate);
        }
        CFRelease(devices);
    }
    if (motor) return true;
    if (!found) fprintf(stderr, "Motor: no built-in trackpad in this user session.\n");
    closeMotor();
    return false;
}

static CFDictionaryRef waveform(CFStringRef type, double strength, double hz, double duration) {
    double delay = 0, frequency = hz / 1000;
    const void *keys[] = { CFSTR("Type"), CFSTR("Amplitude"), CFSTR("DurationMS"),
                           CFSTR("DelayMS"), CFSTR("FrequencykHz") };
    const void *values[] = {
        type, CFNumberCreate(NULL, kCFNumberDoubleType, &strength),
        CFNumberCreate(NULL, kCFNumberDoubleType, &duration),
        CFNumberCreate(NULL, kCFNumberDoubleType, &delay),
        CFNumberCreate(NULL, kCFNumberDoubleType, &frequency)
    };
    CFDictionaryRef result = CFDictionaryCreate(NULL, keys, values, hz ? 5 : 3,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (size_t i = 1; i < 5; ++i) CFRelease(values[i]);
    return result;
}

bool playPulse(Pulse pulse) {
    if (!pulse.count) return true;
    if (!motor || pulse.count > MotorToneCapacity) return false;
    double sum = 0;
    for (size_t i = 0; i < pulse.count; ++i) sum += pulse.tones[i].level;
    if (!(sum > 0) || !isfinite(sum)) return true;

    const double duration = pulse.durationMS > 0 ? fmin(MOTOR_MAX_PULSE_MS, pulse.durationMS) : 15;
    const void *tones[MotorToneCapacity];
    for (size_t i = 0; i < pulse.count; ++i) {
        tones[i] = waveform(CFSTR("Sine"), pulse.tones[i].level / sum, pulse.tones[i].hz, duration);
    }
    CFArrayRef array = CFArrayCreate(NULL, tones, pulse.count, &kCFTypeArrayCallBacks);
    CFDictionaryRef base = waveform(CFSTR("Gaussian"), 0, 0, duration);
    const void *keys[] = { CFSTR("BaseWaveform"), CFSTR("Tones") };
    const void *values[] = { base, array };
    CFDictionaryRef shape = CFDictionaryCreate(NULL, keys, values, 2,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFTypeRef event = makeActuation(shape, 0);
    int32_t status = event ? actuate(event, motor, 0, fmin(MOTOR_MAX_STRENGTH, sum), 0) : -1;
    if (event) CFRelease(event);
    CFRelease(shape);
    CFRelease(base);
    CFRelease(array);
    for (size_t i = 0; i < pulse.count; ++i) CFRelease(tones[i]);
    if (!status) return true;
    fprintf(stderr, "Motor: actuation failed (0x%08x). Haptics stopped.\n", (unsigned)status);
    closeMotor();
    return false;
}
