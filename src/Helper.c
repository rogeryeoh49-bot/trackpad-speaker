#include "Haptics.h"
#include "Transport.h"
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

enum { SliceMS = 15 };
static volatile sig_atomic_t stopping;
static mach_timebase_info_data_t timebase;

static void stopSignal(int signalNumber) { stopping = 1; }

static AudioObjectPropertyAddress address(AudioObjectPropertySelector selector) {
    return (AudioObjectPropertyAddress){ selector, kAudioObjectPropertyScopeGlobal,
                                         kAudioObjectPropertyElementMain };
}
static OSStatus readAudio(AudioObjectID object, AudioObjectPropertySelector selector,
                          UInt32 size, void *result) {
    AudioObjectPropertyAddress property = address(selector);
    return AudioObjectGetPropertyData(object, &property, 0, NULL, &size, result);
}
static AudioDeviceID defaultOutput(void) {
    AudioDeviceID device = kAudioObjectUnknown;
    readAudio(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, sizeof(device), &device);
    return device;
}
static bool trackpadDevice(AudioDeviceID device) {
    CFStringRef uid = NULL;
    if (!device || readAudio(device, kAudioDevicePropertyDeviceUID, sizeof(uid), &uid) || !uid) return false;
    const bool match = CFEqual(uid, CFSTR(DEVICE_UID));
    CFRelease(uid);
    return match;
}

static AudioDeviceID findTrackpadDevice(void) {
    CFStringRef uid = CFSTR(DEVICE_UID);
    AudioDeviceID device = kAudioObjectUnknown;
    AudioObjectPropertyAddress translate = address(kAudioHardwarePropertyTranslateUIDToDevice);
    UInt32 size = sizeof(device);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &translate, sizeof(uid), &uid, &size, &device);
    return device;
}

static UInt32 tuneBufferSize(AudioDeviceID device) {
    AudioObjectPropertyAddress property = address(kAudioDevicePropertyBufferFrameSize);
    UInt32 frames = 0, size = sizeof(frames);
    if (AudioObjectGetPropertyData(device, &property, 0, NULL, &size, &frames)) return 0;
    if (frames <= RealtimeFrames) return frames;
    const UInt32 preferred = RealtimeFrames;
    if (AudioObjectSetPropertyData(device, &property, 0, NULL, sizeof(preferred), &preferred) == noErr) {
        size = sizeof(frames);
        AudioObjectGetPropertyData(device, &property, 0, NULL, &size, &frames);
    }
    return frames;
}

static float outputLevel(AudioDeviceID device) {
    AudioObjectPropertyAddress control = {
        kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain
    };
    UInt32 mute = 0, size = sizeof(mute);
    if (!AudioObjectGetPropertyData(device, &control, 0, NULL, &size, &mute) && mute) return 0;
    control.mSelector = kAudioDevicePropertyVolumeScalar;
    Float32 volume = 1;
    size = sizeof(volume);
    AudioObjectGetPropertyData(device, &control, 0, NULL, &size, &volume);
    return isfinite(volume) ? fmaxf(0, fminf(1, volume)) : 0;
}

static int devices(bool restore) {
    AudioObjectPropertyAddress list = address(kAudioHardwarePropertyDevices);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &list, 0, NULL, &size) || !size) return 1;
    AudioDeviceID *ids = malloc(size);
    if (!ids) return 1;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &list, 0, NULL, &size, ids)) {
        free(ids);
        return 1;
    }
    AudioDeviceID builtin = 0, current = defaultOutput();
    bool found = false;
    for (size_t i = 0; i < size / sizeof(*ids); ++i) {
        AudioObjectPropertyAddress outputs = {
            kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain
        };
        UInt32 outputSize = 0, transport = 0;
        if (AudioObjectGetPropertyDataSize(ids[i], &outputs, 0, NULL, &outputSize) || !outputSize) continue;
        CFStringRef name = NULL;
        if (readAudio(ids[i], kAudioObjectPropertyName, sizeof(name), &name) || !name) continue;
        bool isTrackpad = trackpadDevice(ids[i]);
        found |= isTrackpad;
        char title[256] = {};
        CFStringGetCString(name, title, sizeof(title), kCFStringEncodingUTF8);
        CFRelease(name);
        readAudio(ids[i], kAudioDevicePropertyTransportType, sizeof(transport), &transport);
        if (transport == kAudioDeviceTransportTypeBuiltIn &&
            (!builtin || strcasestr(title, "speaker") != NULL || ids[i] == current)) builtin = ids[i];
        if (!restore) printf("%c %s (HAL %u)%s\n", ids[i] == current ? '*' : ' ', title,
                             ids[i], isTrackpad ? " [" DEVICE_UID "]" : "");
    }
    free(ids);
    if (!restore) return found ? 0 : 2;
    if (!builtin) { fprintf(stderr, "No built-in audio output found.\n"); return 1; }
    const AudioObjectPropertySelector selectors[] = {
        kAudioHardwarePropertyDefaultOutputDevice, kAudioHardwarePropertyDefaultSystemOutputDevice
    };
    for (size_t i = 0; i < sizeof(selectors) / sizeof(*selectors); ++i) {
        AudioObjectPropertyAddress property = address(selectors[i]);
        OSStatus result = AudioObjectSetPropertyData(kAudioObjectSystemObject, &property,
                                                      0, NULL, sizeof(builtin), &builtin);
        if (result) { fprintf(stderr, "Restore failed for %u (OSStatus %d).\n", (unsigned)i, result); return 1; }
    }
    if (defaultOutput() != builtin) { fprintf(stderr, "Built-in output change could not be verified.\n"); return 1; }
    puts("Restored built-in audio output and system sounds.");
    return 0;
}

static void waitUntilNS(uint64_t deadline) {
    uint64_t now = clockNS();
    if (deadline > now) {
        const uint64_t delay = deadline - now;
        mach_wait_until(mach_absolute_time() + delay * timebase.denom / timebase.numer);
    }
}

static void paceInterval(uint64_t *next, uint64_t interval) {
    *next += interval;
    uint64_t now = clockNS();
    if (*next <= now) *next = now;
    else waitUntilNS(*next);
}

static void pace(uint64_t *next) {
    paceInterval(next, SliceMS * NSEC_PER_MSEC);
}

static uint64_t detailOffset(size_t index) {
    return (uint64_t)index * DetailFrames * NSEC_PER_SEC / Rate;
}
static size_t countNonzero(const Frame *pcm, size_t count) {
    size_t result = 0;
    for (size_t i = 0; i < count; ++i)
        result += fabsf(pcm[i].left) > 0.00001f || fabsf(pcm[i].right) > 0.00001f;
    return result;
}

typedef struct {
    size_t pulses, held, mostTones, bands[FineBandCount];
    double peak, low, high;
} MotorStatistics;

typedef struct {
    Pulse pulse;
    AudioDeviceID device;
    uint64_t submitted;
    bool selected, bypassDefault;
} MotorInput;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    bool stopped, pending;
    MotorInput latest;
    MotorStatistics stats;
} MotorWorker;

static bool keepAttack(const MotorInput *first, const MotorInput *next) {
    return first->selected && next->selected && first->device == next->device &&
           first->pulse.attack && first->pulse.count && next->pulse.count && !next->pulse.attack &&
           clockNS() - first->submitted < 30 * NSEC_PER_MSEC;
}

static void publishMotor(MotorWorker *motor, MotorInput input) {
    pthread_mutex_lock(&motor->lock);
    if (!motor->pending || !keepAttack(&motor->latest, &input)) {
        motor->latest = input;
        motor->pending = true;
        pthread_cond_signal(&motor->wake);
    }
    pthread_mutex_unlock(&motor->lock);
}

static MotorStatistics takeMotorStatistics(MotorWorker *motor) {
    pthread_mutex_lock(&motor->lock);
    MotorStatistics result = motor->stats;
    motor->stats = (MotorStatistics){0};
    pthread_mutex_unlock(&motor->lock);
    return result;
}

static void *runMotor(void *context) {
    MotorWorker *motor = context;
    bool opened = false, failed = false;
    uint64_t until = 0;
    for (;;) {
        pthread_mutex_lock(&motor->lock);
        while (!motor->stopped && !motor->pending) pthread_cond_wait(&motor->wake, &motor->lock);
        if (motor->stopped) {
            pthread_mutex_unlock(&motor->lock);
            break;
        }
        MotorInput input = motor->latest;
        motor->pending = false;
        pthread_mutex_unlock(&motor->lock);

        if (input.selected && input.pulse.count && !failed) {
            waitUntilNS(until);
            // The audio thread may update the spectrum while a pulse is playing.
            // Keep one pending input and prefer the newest frame at the handover.
            pthread_mutex_lock(&motor->lock);
            const bool stop = motor->stopped;
            if (motor->pending && !keepAttack(&input, &motor->latest)) {
                input = motor->latest;
                motor->pending = false;
            }
            pthread_mutex_unlock(&motor->lock);
            if (stop) break;
        }

        if (!input.selected || (!input.bypassDefault && defaultOutput() != input.device)) {
            if (opened) closeMotor();
            opened = false;
            until = 0;
            continue;
        }

        const uint64_t now = clockNS();
        if (failed || !input.pulse.count || now - input.submitted > 40 * NSEC_PER_MSEC) continue;
        const float volume = outputLevel(input.device);
        if (volume <= 0) continue;
        if (!opened) opened = openMotor();
        if (!opened) { failed = true; continue; }

        double strength = 0;
        for (size_t i = 0; i < input.pulse.count; ++i) {
            input.pulse.tones[i].level *= volume;
            strength += input.pulse.tones[i].level;
        }
        const uint64_t onset = clockNS();
        if (!playPulse(input.pulse)) {
            opened = false;
            failed = true;
            continue;
        }
        until = onset + (uint64_t)round(input.pulse.durationMS * NSEC_PER_MSEC);

        pthread_mutex_lock(&motor->lock);
        MotorStatistics *stats = &motor->stats;
        ++stats->pulses;
        stats->held += input.pulse.durationMS > 15;
        if (input.pulse.count > stats->mostTones) stats->mostTones = input.pulse.count;
        stats->peak = fmax(stats->peak, strength);
        for (size_t i = 0; i < input.pulse.count; ++i) {
            const double hz = input.pulse.tones[i].hz;
            const int band = hz < 75 ? 0 : hz >= 3900 ? FineBandCount - 1 : fineBand(hz);
            if (band >= 0) ++stats->bands[band];
            stats->low = stats->low > 0 ? fmin(stats->low, hz) : hz;
            stats->high = fmax(stats->high, hz);
        }
        pthread_mutex_unlock(&motor->lock);
    }
    if (opened) closeMotor();
    return NULL;
}

static CFStringRef preferenceDomain(void) { return CFSTR("org.rogeryeoh.trackpad-speaker"); }
static CFStringRef bassPreference(void) { return CFSTR("BassDisabled"); }

static bool bassDisabled(void) {
    return CFPreferencesGetAppBooleanValue(bassPreference(), preferenceDomain(), NULL);
}

static int bassCutoff(void) {
    const CFIndex hz = CFPreferencesGetAppIntegerValue(CFSTR("BassCutoffHz"), preferenceDomain(), NULL);
    return hz >= 40 && hz <= 3900 ? (int)hz : 250;
}

static int bassCommand(const char *mode, const char *cutoff) {
    if (mode) {
        const bool disabled = !strcmp(mode, "off");
        if (!disabled && strcmp(mode, "on")) return 64;
        if (cutoff) {
            char *end = NULL;
            const long parsed = strtol(cutoff, &end, 10);
            if (!disabled || end == cutoff || *end || parsed < 40 || parsed > 3900) {
                fputs("Use --bass off with an integer cutoff between 40 and 3900 Hz.\n", stderr);
                return 64;
            }
            const int hz = (int)parsed;
            CFNumberRef value = CFNumberCreate(NULL, kCFNumberIntType, &hz);
            if (!value) return 1;
            CFPreferencesSetAppValue(CFSTR("BassCutoffHz"), value, preferenceDomain());
            CFRelease(value);
        }
        CFPreferencesSetAppValue(bassPreference(), disabled ? kCFBooleanTrue : kCFBooleanFalse,
                                 preferenceDomain());
        if (!CFPreferencesAppSynchronize(preferenceDomain())) {
            fputs("Could not save the bass setting.\n", stderr);
            return 1;
        }
    }
    if (bassDisabled()) printf("Bass off (below %d Hz).\n", bassCutoff());
    else puts("Bass on.");
    return 0;
}

static int monitor(bool dry, const char *testService, bool targetDeviceDirectly) {
    const bool bypassDefault = testService || targetDeviceDirectly;
    const int cutoff = bassDisabled() ? bassCutoff() : 0;
    Mapper mapper;
    PulseTiming timing = {0};
    initializeMapper(&mapper);
    MotorWorker motor = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };
    pthread_t motorThread;
    const bool motorRunning = !dry && pthread_create(&motorThread, NULL, runMotor, &motor) == 0;
    if (!dry && !motorRunning) fputs("Motor worker could not start. PCM monitoring only.\n", stderr);
    bool previousSelected = false, previousConnected = false;
    size_t input = 0, audible = 0;
    uint64_t lost = 0, next = clockNS(), lastReport = 0, lastPCM = 0, lastTuning = 0;
    UInt32 halFrames = 0;
    bool idleAnnounced = false;
    xpc_connection_t reader = openReader(testService ? testService : SERVICE, !testService);
    fprintf(stderr, "%s. %s Ctrl-C quits.\n",
            dry ? "PCM only (motor disabled)" : "Waiting for live PCM",
            bypassDefault ? "Listening for an explicit test route." : "Select Trackpad Speaker in Sound output.");
    while (!stopping) {
        const bool wantsPCM = bypassDefault || trackpadDevice(defaultOutput());
        Frame pcm[Slice];
        const int frames = pullPCM(reader, pcm, &lost, wantsPCM);
        const AudioDeviceID device = targetDeviceDirectly && !testService ? findTrackpadDevice() : defaultOutput();
        const bool selected = wantsPCM && (testService || trackpadDevice(device));
        const bool connected = frames >= 0;
        const uint64_t current = clockNS();
        if (selected && !testService && (!lastTuning || current - lastTuning >= 200 * NSEC_PER_MSEC)) {
            halFrames = tuneBufferSize(device);
            lastTuning = current;
        }
        if (!selected || !connected || (frames == 0 && !fresh(lastPCM, clockNS(), 55 * NSEC_PER_MSEC))) {
            timing = (PulseTiming){0};
            if (!selected || !connected || lastPCM) initializeMapper(&mapper);
            lastPCM = 0;
            if (motorRunning && (!idleAnnounced || selected != previousSelected || connected != previousConnected))
                publishMotor(&motor, (MotorInput){ {0}, device, clockNS(), selected && connected, bypassDefault });
            idleAnnounced = true;
        } else if (frames > 0) {
            idleAnnounced = false;
            lastPCM = current;
            input += frames;
            audible += countNonzero(pcm, frames);
            // Process each millisecond as soon as the HAL frames arrive.
            for (size_t offset = 0; offset < (size_t)frames && !stopping; offset += RealtimeFrames) {
                Pulse pulse = mapRealtime(&mapper, pcm + offset);
                if (cutoff) removeBass(&pulse, cutoff);
                preparePulseTiming(&timing, &pulse);
                if (motorRunning)
                    publishMotor(&motor, (MotorInput){pulse, device, clockNS(), true, bypassDefault});
            }
        }
        const uint64_t now = clockNS();
        if (!lastReport || now - lastReport >= NSEC_PER_SEC ||
            previousSelected != selected || previousConnected != connected) {
            const MotorStatistics stats = takeMotorStatistics(&motor);
            fprintf(stderr, "route=%s relay=%s frames=%zu nonzero=%zu pulses=%zu motor_peak=%.4f drops=%llu pitch_hz=%.0f..%.0f bands=%zu/%zu/%zu/%zu/%zu/%zu/%zu/%zu held=%zu max_tones=%zu hal_frames=%u\n",
                    selected ? "trackpad" : "other", connected ? "connected" : "unavailable",
                    input, audible, stats.pulses, stats.peak, lost, stats.low, stats.high,
                    stats.bands[0], stats.bands[1], stats.bands[2], stats.bands[3],
                    stats.bands[4], stats.bands[5], stats.bands[6], stats.bands[7], stats.held, stats.mostTones, halFrames);
            previousSelected = selected;
            previousConnected = connected;
            lastReport = now;
            input = audible = 0;
        }
        if (selected) {
            paceInterval(&next, (uint64_t)RealtimeFrames * NSEC_PER_SEC / Rate);
        } else {
            usleep(85000);
            next = clockNS();
        }
    }
    if (motorRunning) {
        pthread_mutex_lock(&motor.lock);
        motor.stopped = true;
        pthread_cond_signal(&motor.wake);
        pthread_mutex_unlock(&motor.lock);
        pthread_join(motorThread, NULL);
    }
    pthread_cond_destroy(&motor.wake);
    pthread_mutex_destroy(&motor.lock);
    xpc_connection_cancel(reader);
    xpc_release(reader);
    return 0;
}

static CFURLRef fileURL(const char *path) {
    return CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
}

enum { SweepSeconds = 10 };
static const double sweepLow = 80, sweepHigh = 3800;

static double sweepFrequency(double seconds, double low, double high, unsigned duration) {
    const double fraction = fmax(0, fmin(1, seconds / duration));
    return low * exp(log(high / low) * fraction);
}

static int sweepMotor(double low, double high, unsigned seconds) {
    if (!openMotor()) return 1;
    const AudioDeviceID device = findTrackpadDevice();
    const uint64_t length = (uint64_t)seconds * NSEC_PER_SEC;
    uint64_t elapsed = 0;
    uint64_t nextReport = 0;
    double previous = 0;
    unsigned count = 0;
    int status = 0;
    printf("Direct motor sweep: %.0f to %.0f Hz, continuously rising. Ctrl-C stops.\n", low, high);
    while (elapsed < length && !stopping) {
        // Each motor command holds a constant frequency. Advance along a logarithmic
        // curve and make the adjacent commands meet at full sine-wave cycles.
        const bool final = elapsed + 25 * NSEC_PER_MSEC >= length;
        const double hz = final ? high : sweepFrequency((double)elapsed / NSEC_PER_SEC, low, high, seconds);
        const double duration = fmax(1, round(0.022 * hz)) * 1000 / hz;
        const uint64_t interval = (uint64_t)round(duration * NSEC_PER_MSEC);
        if (hz <= previous) {
            fprintf(stderr, "Sweep frequency ordering failed at %.3f Hz.\n", hz);
            status = 1;
            break;
        }
        if (elapsed >= nextReport || final) {
            printf("%4.1f s   %4.0f Hz\n", (double)elapsed / NSEC_PER_SEC, hz);
            fflush(stdout);
            nextReport += NSEC_PER_SEC;
        }
        const float volume = device ? outputLevel(device) : 0.55f;
        const Pulse pulse = { .tones = {{hz, volume}}, .count = 1, .durationMS = duration };
        const uint64_t onset = clockNS();
        if (!playPulse(pulse)) { status = 1; break; }
        waitUntilNS(onset + interval);
        previous = hz;
        ++count;
        elapsed += interval;
        if (final) break;
    }
    closeMotor();
    if (!status && !stopping) {
        if (previous != high) {
            fputs("Sweep ended before its upper frequency.\n", stderr);
            return 1;
        }
        printf("Finished %u strictly ascending frequency commands.\n", count);
    }
    return status;
}

static int renderSweep(const char *path) {
    enum { RenderFrames = 4096 };
    const size_t total = Rate * SweepSeconds;
    Frame pcm[RenderFrames];
    CFURLRef url = fileURL(path);
    ExtAudioFileRef file = NULL;
    OSStatus status = ExtAudioFileCreateWithURL(url, kAudioFileWAVEType, &PCMFormat, NULL,
                                               kAudioFileFlags_EraseFile, &file);
    CFRelease(url);
    if (!status)
        status = ExtAudioFileSetProperty(file, kExtAudioFileProperty_ClientDataFormat, sizeof(PCMFormat), &PCMFormat);

    double phase = 0;
    for (size_t base = 0; !status && base < total; base += RenderFrames) {
        const UInt32 count = (UInt32)(total - base < RenderFrames ? total - base : RenderFrames);
        for (size_t offset = 0; offset < count; ++offset) {
            const size_t i = base + offset;
            const double hz = sweepFrequency((double)i / Rate, sweepLow, sweepHigh, SweepSeconds);
            const double fade = fmin(1, fmin(i, total - 1 - i) / (0.012 * Rate));
            const float sample = 0.45 * fade * sin(phase);
            pcm[offset] = (Frame){sample, sample};
            phase += 2 * M_PI * hz / Rate;
            if (phase >= 2 * M_PI) phase -= 2 * M_PI;
        }
        AudioBufferList buffers = { 1, {{ 2, count * sizeof(Frame), pcm }} };
        status = ExtAudioFileWrite(file, count, &buffers);
    }
    if (file) {
        OSStatus finish = ExtAudioFileDispose(file);
        if (!status) status = finish;
    }
    if (status) fprintf(stderr, "Could not render sweep (OSStatus %d).\n", status);
    return status ? 1 : 0;
}

static int audition(const char *path, Mapping mapping, const char *renderPath) {
    CFURLRef url = fileURL(path);
    ExtAudioFileRef source = NULL, destination = NULL;
    OSStatus status = ExtAudioFileOpenURL(url, &source);
    CFRelease(url);
    if (status) goto done;
    status = ExtAudioFileSetProperty(source, kExtAudioFileProperty_ClientDataFormat, sizeof(PCMFormat), &PCMFormat);
    if (status) goto done;
    if (renderPath) {
        url = fileURL(renderPath);
        status = ExtAudioFileCreateWithURL(url, kAudioFileWAVEType, &PCMFormat, NULL,
                                          kAudioFileFlags_EraseFile, &destination);
        CFRelease(url);
        if (status) goto done;
        status = ExtAudioFileSetProperty(destination, kExtAudioFileProperty_ClientDataFormat,
                                         sizeof(PCMFormat), &PCMFormat);
        if (status) goto done;
    } else if (!openMotor()) {
        status = -1;
        goto done;
    }

    Mapper mapper;
    PulseTiming timing = {0};
    const bool waveformTiming = mapping == FocusedSpectrum || mapping == Spectrum || mapping == FineBands;
    initializeMapper(&mapper);
    uint64_t next = clockNS(), motorUntil = 0;
    unsigned frameCount = 0, nonzero = 0, pulseCount = 0;
    Pulse rendered = {0};
    size_t renderedOffset = 0;
    double lowPitch = INFINITY, highPitch = 0, peakStrength = 0;
    // Use exactly the same first four seconds for both mappings.
    while (!stopping && frameCount < 4 * Rate) {
        Frame pcm[Slice] = {};
        UInt32 count = 4 * Rate - frameCount < Slice ? 4 * Rate - frameCount : Slice;
        AudioBufferList buffers = { 1, {{ 2, count * sizeof(Frame), pcm }} };
        status = ExtAudioFileRead(source, &count, &buffers);
        if (status || !count) break;
        frameCount += count;
        nonzero += countNonzero(pcm, count);
        Pulse commands[2];
        size_t commandCount = 1;
        if (mapping == Detail) commandCount = mapDetail(&mapper, pcm, commands);
        else commands[0] = mapPCM(&mapper, pcm, mapping);
        if (waveformTiming) {
            preparePulseTiming(&timing, &commands[0]);
            if (!destination && motorUntil >= next + SliceMS * NSEC_PER_MSEC)
                commands[0] = (Pulse){0};
        } else if (mapping == ClearBands && !holdStablePulse(&timing, &commands[0])) {
            commands[0] = (Pulse){0};
        }

        const uint64_t start = clockNS();
        for (size_t command = 0; command < commandCount; ++command) {
            const Pulse pulse = commands[command];
            const size_t offset = command * DetailFrames;
            if (offset >= count) break;
            if (pulse.count) {
                ++pulseCount;
                double strength = 0;
                for (size_t i = 0; i < pulse.count; ++i) {
                    lowPitch = fmin(lowPitch, pulse.tones[i].hz);
                    highPitch = fmax(highPitch, pulse.tones[i].hz);
                    strength += pulse.tones[i].level;
                }
                peakStrength = fmax(peakStrength, strength);
            }
            if (destination && (waveformTiming || mapping == ClearBands)) {
                bool pending = pulse.count > 0;
                if (mapping == ClearBands && pending) {
                    rendered = pulse;
                    renderedOffset = 0;
                    pending = false;
                }
                double duration = rendered.durationMS * Rate / 1000;
                for (size_t i = 0; i < count; ++i, ++renderedOffset) {
                    if (pending && renderedOffset >= duration) {
                        rendered = pulse;
                        renderedOffset = 0;
                        duration = rendered.durationMS * Rate / 1000;
                        pending = false;
                    }
                    double sample = 0;
                    if (renderedOffset < duration) {
                        for (size_t tone = 0; tone < rendered.count; ++tone)
                            sample += rendered.tones[tone].level *
                                      sin(2 * M_PI * rendered.tones[tone].hz * renderedOffset / Rate);
                    }
                    pcm[i] = (Frame){sample, sample};
                }
            } else if (destination) {
                const size_t maxFrames = commandCount == 2 ? DetailFrames : Slice;
                const size_t frames = count - offset < maxFrames ? count - offset : maxFrames;
                const double pulseFrames = pulse.durationMS > 0 ? pulse.durationMS * Rate / 1000 : maxFrames;
                for (size_t i = 0; i < frames; ++i) {
                    double sample = 0;
                    const double fade = mapping <= Focus ? 1 : fmin(1, fmin(i, maxFrames - 1 - i) / 24.0);
                    if (i < pulseFrames) {
                        for (size_t tone = 0; tone < pulse.count; ++tone)
                            sample += pulse.tones[tone].level * sin(2 * M_PI * pulse.tones[tone].hz * i / Rate);
                    }
                    pcm[offset + i] = (Frame){ sample * fade, sample * fade };
                }
            } else if (pulse.count) {
                if (waveformTiming) waitUntilNS(motorUntil);
                else if (command) waitUntilNS(start + detailOffset(command));
                if (stopping) break;
                const uint64_t onset = clockNS();
                if (!playPulse(pulse)) { status = -1; break; }
                motorUntil = onset + (uint64_t)round(pulse.durationMS * NSEC_PER_MSEC);
            }
        }
        if (status) break;
        if (destination) {
            buffers.mBuffers[0].mDataByteSize = count * sizeof(Frame);
            status = ExtAudioFileWrite(destination, count, &buffers);
            if (status) break;
        } else {
            pace(&next);
        }
    }
    const char *mappingName = mapping == FocusedSpectrum ? "focused playback" : mapping == Spectrum ? "continuous frequency tracking" : mapping == FineBands ? "eight bands" : mapping == ClearBands ? "clear bands" : mapping == NativeBands ? "native bands" : mapping == Detail ? "detail" : mapping == Focus ? "focused melody" :
                              mapping == Melody ? "melody" : mapping == FixedBands ? "fixed bands" : "single peak";
    fprintf(stderr, "%s %s: %u PCM frames, %u nonzero, %u active slices, %.0f–%.0f Hz, peak strength %.3f.\n",
            renderPath ? "Preview" : "Motor", mappingName, frameCount, nonzero, pulseCount,
            isfinite(lowPitch) ? lowPitch : 0, highPitch, peakStrength);
done:
    if (source) ExtAudioFileDispose(source);
    if (destination) {
        OSStatus finish = ExtAudioFileDispose(destination);
        if (!status) status = finish;
    }
    closeMotor();
    if (status) fprintf(stderr, "Audition stopped (OSStatus %d).\n", status);
    return status ? 1 : 0;
}

#ifdef TRACKPAD_TEST
typedef struct {
    const Frame *samples;
    size_t count, cursor;
    _Atomic int error;
} QueueTest;

static void feedTestQueue(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    QueueTest *test = context;
    const size_t available = test->count - test->cursor;
    size_t count = buffer->mAudioDataBytesCapacity / sizeof(Frame);
    if (count > available) count = available;
    if (!count) return;
    buffer->mAudioDataByteSize = count * sizeof(Frame);
    memcpy(buffer->mAudioData, test->samples + test->cursor, buffer->mAudioDataByteSize);
    test->cursor += count;
    OSStatus status = AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
    if (status) atomic_store(&test->error, status);
}

static int sendToInstalledDriver(const char *path) {
    CFURLRef url = fileURL(path);
    ExtAudioFileRef file = NULL;
    OSStatus status = ExtAudioFileOpenURL(url, &file);
    CFRelease(url);
    if (status) { fprintf(stderr, "Open test audio failed: %d\n", status); return 1; }
    UInt32 count = 4 * Rate;
    Frame *samples = calloc(count, sizeof(Frame));
    AudioBufferList buffers = { 1, {{ 2, count * sizeof(Frame), samples }} };
    AudioQueueRef queue = NULL;
    if (!samples) { status = -1; goto cleanup; }
    status = ExtAudioFileSetProperty(file, kExtAudioFileProperty_ClientDataFormat, sizeof(PCMFormat), &PCMFormat);
    if (!status) status = ExtAudioFileRead(file, &count, &buffers);
    if (status || !count) { if (!status) status = -1; goto cleanup; }

    QueueTest test = { .samples = samples, .count = count };
    status = AudioQueueNewOutput(&PCMFormat, feedTestQueue, &test, NULL, NULL, 0, &queue);
    if (status) goto cleanup;
    // Explicitly route this queue only. The system default is untouched.
    CFStringRef target = CFSTR(DEVICE_UID);
    status = AudioQueueSetProperty(queue, kAudioQueueProperty_CurrentDevice, &target, sizeof(target));
    if (status) goto cleanup;
    for (int i = 0; i < 3; ++i) {
        AudioQueueBufferRef buffer = NULL;
        status = AudioQueueAllocateBuffer(queue, Slice * sizeof(Frame), &buffer);
        if (status) goto cleanup;
        feedTestQueue(&test, queue, buffer);
    }
    status = atomic_load(&test.error);
    if (!status) status = AudioQueueStart(queue, NULL);
    if (!status) {
        const uint64_t finish = clockNS() + (uint64_t)count * NSEC_PER_SEC / Rate + 300 * NSEC_PER_MSEC;
        while (!stopping && clockNS() < finish && !atomic_load(&test.error)) usleep(10000);
        status = atomic_load(&test.error);
    }
cleanup:
    if (queue) AudioQueueDispose(queue, true);
    ExtAudioFileDispose(file);
    free(samples);
    if (status) { fprintf(stderr, "Explicit HAL output test failed: OSStatus %d\n", status); return 1; }
    printf("Routed %u test PCM frames directly to Trackpad Speaker.\n", count);
    return 0;
}

static int sendTest(const char *service) {
    startTransport(service, false);
    uint64_t next = clockNS();
    Frame pcm[Slice];
    for (size_t tick = 0; tick < 135; ++tick) {
        if (tick == 64) {
            // Force one bounded producer overflow and allow recovery.
            submitPCM(pcm, Capacity + 1);
        } else if (tick == 95) {
            resetTransport();
        } else if (tick < 95) {
            for (size_t i = 0; i < Slice; ++i) {
                float level = 0.2 * sin(2 * M_PI * 355 * (tick * Slice + i) / Rate);
                pcm[i] = (Frame){ level, level };
            }
            submitPCM(pcm, Slice);
        }
        pace(&next);
    }
    return 0;
}
#endif

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "--run";
    if (!strcmp(mode, "--relay")) return runRelay(SERVICE, false);
#ifdef TRACKPAD_TEST
    if (argc == 3 && !strcmp(mode, "--test-relay")) return runRelay(argv[2], true);
#endif
    signal(SIGINT, stopSignal);
    signal(SIGTERM, stopSignal);
    mach_timebase_info(&timebase);
    if (!strcmp(mode, "--run") || !strcmp(mode, "--dry-run")) {
        if (geteuid() == 0) { fprintf(stderr, "Run the helper in your login session.\n"); return 1; }
        return monitor(!strcmp(mode, "--dry-run"), NULL, false);
    }
    if (argc == 2 && !strcmp(mode, "--sweep")) return sweepMotor(sweepLow, sweepHigh, SweepSeconds);
    if (argc == 2 && !strcmp(mode, "--sweep-low")) return sweepMotor(40, 120, 4);
    if (argc == 3 && !strcmp(mode, "--render-sweep")) return renderSweep(argv[2]);
    if (argc <= 4 && !strcmp(mode, "--bass"))
        return bassCommand(argc >= 3 ? argv[2] : NULL, argc == 4 ? argv[3] : NULL);
    if (!strcmp(mode, "--devices")) return devices(false);
    if (!strcmp(mode, "--restore-output")) return devices(true);
    if (!strcmp(mode, "--probe-motor")) {
        bool opened = openMotor();
        closeMotor();
        return opened ? 0 : 1;
    }
    if (argc >= 4 && (!strcmp(mode, "--audition") || !strcmp(mode, "--render"))) {
        const bool focused = !strcmp(argv[2], "focused");
        const bool spectrum = !strcmp(argv[2], "spectrum");
        const bool fine = !strcmp(argv[2], "fine");
        const bool clear = !strcmp(argv[2], "clear");
        const bool native = !strcmp(argv[2], "native");
        const bool detail = !strcmp(argv[2], "detail");
        const bool focus = !strcmp(argv[2], "focus");
        const bool melody = !strcmp(argv[2], "melody");
        const bool bands = !strcmp(argv[2], "bands");
        const bool peak = !strcmp(argv[2], "peak");
        if (focused || spectrum || fine || clear || native || detail || focus || melody || bands || peak) {
            const Mapping mapping = focused ? FocusedSpectrum : spectrum ? Spectrum : fine ? FineBands : clear ? ClearBands : native ? NativeBands : detail ? Detail : focus ? Focus : melody ? Melody : bands ? FixedBands : SinglePeak;
            if (!strcmp(mode, "--audition") && argc == 4) return audition(argv[3], mapping, NULL);
            if (!strcmp(mode, "--render") && argc == 5) return audition(argv[3], mapping, argv[4]);
        }
    }
#ifdef TRACKPAD_TEST
    if (argc == 3 && !strcmp(mode, "--test-send-installed")) return sendToInstalledDriver(argv[2]);
    if (argc == 2 && !strcmp(mode, "--test-receive-installed")) return monitor(false, NULL, true);
    if (argc == 3 && !strcmp(mode, "--test-send")) return sendTest(argv[2]);
    if (argc == 3 && !strcmp(mode, "--test-receive")) return monitor(true, argv[2], true);
#endif
    fprintf(stderr, "Use --run, --dry-run, --bass [on|off [HZ]], --devices, --restore-output, --probe-motor, --sweep, --sweep-low, --render-sweep WAV, "
            "--audition focused|spectrum|fine|clear|native|detail|focus|melody|bands|peak FILE, or --render focused|spectrum|fine|clear|native|detail|focus|melody|bands|peak FILE WAV.\n");
    return 64;
}
