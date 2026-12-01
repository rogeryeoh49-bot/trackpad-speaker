#pragma once
#include "PCM.h"
enum { BandCount = 4, MotorToneCapacity = 16, NativeBandCount = 3, FineBandCount = 8, Decimation = 2, PitchWindow = 864, AttackWindow = 432, LowPitchWindow = 1536, TrackingBins = 336, DetailFrames = Slice / 2 };
#define MOTOR_MAX_STRENGTH 1.0
#define MOTOR_MAX_PULSE_MS 45
typedef enum { FocusedSpectrum, Spectrum, FineBands, ClearBands, NativeBands, Detail, Focus, Melody, FixedBands, SinglePeak } Mapping;
typedef struct { double b0, b2, a1, a2, z1, z2; } BandFilter;
typedef struct {
    BandFilter filters[BandCount];
    double levels[BandCount];
    unsigned silentSlices;
    float history[LowPitchWindow];
    float previousReal[2][TrackingBins], previousImag[2][TrackingBins];
    bool spectrumReady;
    double attackLowpass, upperEnvelope, upperPrevious;
    size_t trackedCount;
    double voiceFormants[2];
    double trackedHz[MotorToneCapacity], trackedLevel[MotorToneCapacity];
    double lowpass, strength, primaryHz, pendingHz, secondaryHz;
    unsigned pendingSlices, pitchedSlices;
    double registerScale;
    double bandHz[FineBandCount], bandLevel[FineBandCount];
} Mapper;
typedef struct { double hz, level; } Tone;
typedef struct { Tone tones[MotorToneCapacity]; size_t count; double durationMS, periodHz; bool attack, smooth; unsigned analysisFrames; } Pulse;
typedef struct { Pulse previous; unsigned stableFrames; bool holding; } PulseTiming;

void initializeMapper(Mapper *mapper);
int nativeBand(double hz);
int fineBand(double hz);
Pulse mapPCM(Mapper *mapper, const Frame frames[Slice], Mapping mapping);
Pulse mapRealtime(Mapper *mapper, const Frame frames[RealtimeFrames]);
size_t mapDetail(Mapper *mapper, const Frame frames[Slice], Pulse pulses[2]);
void removeBass(Pulse *pulse, double cutoffHz);
void preparePulseTiming(PulseTiming *timing, Pulse *pulse);
bool holdStablePulse(PulseTiming *timing, Pulse *pulse);
bool openMotor(void);
bool playPulse(Pulse pulse);
void closeMotor(void);
