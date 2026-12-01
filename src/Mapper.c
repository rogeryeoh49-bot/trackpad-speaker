#include "Haptics.h"
#include <Accelerate/Accelerate.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>

static const double frequencies[BandCount] = { 160, 355, 770, 1650 };
static const double comparisonCap = 0.26;

static double mono(Frame frame) {
    double signal = 0.5 * ((double)frame.left + frame.right);
    return isfinite(signal) ? fmax(-1, fmin(1, signal)) : 0;
}
void initializeMapper(Mapper *mapper) {
    *mapper = (Mapper){0};
    for (size_t band = 0; band < BandCount; ++band) {
        const double angle = 2 * M_PI * frequencies[band] / Rate;
        const double alpha = sin(angle) / (2 * 1.05);
        const double denominator = 1 + alpha;
        mapper->filters[band] = (BandFilter){
            alpha / denominator, -alpha / denominator,
            -2 * cos(angle) / denominator, (1 - alpha) / denominator, 0, 0
        };
    }
}

static Pulse strongestFrequency(const Frame frames[Slice], double rms) {
    // A comparison baseline: select one peak from a 100–2500 Hz Goertzel scan.
    Pulse pulse = {0};
    if (rms < 0.003) return pulse;
    double window[Slice];
    for (size_t i = 0; i < Slice; ++i) {
        window[i] = mono(frames[i]) * (0.5 - 0.5 * cos(2 * M_PI * i / (Slice - 1)));
    }
    double strongest = 0;
    for (double hz = 100; hz <= 2500; hz += 50) {
        const double coefficient = 2 * cos(2 * M_PI * hz / Rate);
        double previous = 0, second = 0;
        for (size_t i = 0; i < Slice; ++i) {
            const double next = window[i] + coefficient * previous - second;
            second = previous;
            previous = next;
        }
        double power = previous * previous + second * second - coefficient * previous * second;
        if (power > strongest) {
            strongest = power;
            pulse.tones[0].hz = hz;
        }
    }
    if (strongest > 0) {
        pulse.tones[0].level = fmin(comparisonCap, 0.55 * sqrt(rms));
        pulse.count = 1;
    }
    return pulse;
}

static Pulse mapBands(Mapper *mapper, const Frame frames[Slice], Mapping mapping) {
    double power[BandCount] = {0}, overall = 0;
    for (size_t i = 0; i < Slice; ++i) {
        const double sample = mono(frames[i]);
        overall += sample * sample;
        for (size_t band = 0; band < BandCount; ++band) {
            BandFilter *f = &mapper->filters[band];
            const double filtered = f->b0 * sample + f->z1;
            f->z1 = f->z2 - f->a1 * filtered;
            f->z2 = f->b2 * sample - f->a2 * filtered;
            power[band] += filtered * filtered;
        }
    }
    double rms = sqrt(overall / Slice);
    if (mapping == SinglePeak) return strongestFrequency(frames, rms);

    const bool quiet = rms < 0.003;
    const unsigned quietSlices = quiet ? mapper->silentSlices + 1 : 0;
    mapper->silentSlices = quietSlices < 2 ? quietSlices : 2;
    Pulse pulse = {0};
    if (mapper->silentSlices == 2) {
        memset(mapper->levels, 0, sizeof(mapper->levels));
        return pulse;
    }

    double sum = 0;
    for (size_t band = 0; band < BandCount; ++band) {
        const double envelope = sqrt(power[band] / Slice);
        const double target = quiet ? 0 : 0.38 * sqrt(fmax(0, envelope - 0.002));
        double *level = &mapper->levels[band];
        *level += (target > *level ? 0.62 : 0.30) * (target - *level);
        if (*level > 0.005) {
            pulse.tones[pulse.count++] = (Tone){ frequencies[band], *level };
            sum += *level;
        }
    }
    if (sum > comparisonCap) {
        for (size_t i = 0; i < pulse.count; ++i) pulse.tones[i].level *= comparisonCap / sum;
    }
    return pulse;
}

enum { SpectrumBits = 11, SpectrumSize = 1 << SpectrumBits, AnalysisRate = Rate / Decimation };
static FFTSetup fft;
static float hann[PitchWindow], lowHann[LowPitchWindow], attackHann[AttackWindow];
static pthread_once_t spectralSetup = PTHREAD_ONCE_INIT;

static void prepareSpectrum(void) {
    fft = vDSP_create_fftsetup(SpectrumBits, kFFTRadix2);
    for (size_t i = 0; i < PitchWindow; ++i)
        hann[i] = 0.5 - 0.5 * cos(2 * M_PI * i / (PitchWindow - 1));
    for (size_t i = 0; i < LowPitchWindow; ++i)
        lowHann[i] = 0.5 - 0.5 * cos(2 * M_PI * i / (LowPitchWindow - 1));
    for (size_t i = 0; i < AttackWindow; ++i)
        attackHann[i] = 0.5 - 0.5 * cos(2 * M_PI * i / (AttackWindow - 1));
}

typedef struct { double hz, score; } Peak;

static double distance(double a, double b) {
    return fabs(log(a / b));
}

static double followPrimary(Mapper *mapper, Peak strongest, Peak continuing) {
    const double sameNote = 0.072;
    if (!mapper->primaryHz || distance(strongest.hz, mapper->primaryHz) < sameNote) {
        mapper->pendingSlices = 0;
        return mapper->primaryHz ? 0.60 * strongest.hz + 0.40 * mapper->primaryHz : strongest.hz;
    }
    if (continuing.score >= 0.82 * strongest.score) {
        mapper->pendingSlices = 0;
        return 0.55 * continuing.hz + 0.45 * mapper->primaryHz;
    }

    // Confirm a major change for two slices when the previous note is still present.
    if (!mapper->pendingHz || distance(strongest.hz, mapper->pendingHz) >= sameNote)
        mapper->pendingSlices = 0;
    mapper->pendingHz = strongest.hz;
    if (++mapper->pendingSlices >= 2 || continuing.score < 0.23 * strongest.score) {
        mapper->pendingSlices = 0;
        return strongest.hz;
    }
    return continuing.hz;
}

static double motorFrequency(double hz) {
    // Move very low musical notes into a more audible octave while preserving their pitch class.
    while (hz < 155) hz *= 2;
    return hz;
}

static double harmonicMagnitude(const float *powers, double hz, double binWidth) {
    const size_t bin = (size_t)round(hz / binWidth);
    if (bin < 1 || bin >= SpectrumSize / 2 - 1) return 0;
    return sqrt(fmax(powers[bin], fmax(powers[bin - 1], powers[bin + 1])));
}

static Peak chooseLead(const Peak *peaks, size_t count, const float *powers, double binWidth,
                       Peak strongest, const Mapper *mapper) {
    Peak lead = {0};
    for (size_t i = 0; i < count; ++i) {
        if (peaks[i].score < 0.16 * strongest.score) continue;
        for (unsigned divisor = 1; divisor <= 3; ++divisor) {
            double hz = peaks[i].hz / divisor;
            if (hz < 95 || hz > 1800) continue;
            const double fundamental = harmonicMagnitude(powers, hz, binWidth);
            const double second = harmonicMagnitude(powers, 2 * hz, binWidth);
            const double third = harmonicMagnitude(powers, 3 * hz, binWidth);
            if (divisor > 1 && (second < 0.18 * strongest.score || third < 0.13 * strongest.score))
                continue;
            // A missing fundamental needs support from at least two partials.
            double score = fundamental + 0.56 * second + 0.43 * third
                         + 0.25 * harmonicMagnitude(powers, 4 * hz, binWidth);
            score *= fmin(1.14, sqrt(hz / 210));
            if (mapper->primaryHz && distance(hz, mapper->primaryHz) < 0.085)
                score *= 1.14;
            if (score > lead.score) lead = (Peak){ hz, score };
        }
    }
    return lead.score > 0 ? lead : strongest;
}

static double cycleDuration(double hz, size_t frames) {
    return fmax(1, floor(hz * frames / Rate)) * 1000 / hz;
}

static Pulse focusedPulse(Mapper *mapper, Peak lead, Peak continuing, size_t frames) {
    mapper->primaryHz = followPrimary(mapper, lead, continuing);
    if (!mapper->registerScale) {
        // Pick one octave for the phrase. Keep that shift through note changes.
        mapper->registerScale = exp2(round(log2(1120 / mapper->primaryHz)));
    }
    double hz = mapper->primaryHz * mapper->registerScale;
    while (hz > 3300) hz *= 0.5;
    while (hz < 275) hz *= 2;
    return (Pulse){ .tones = {{ hz, mapper->strength }}, .count = 1,
                    .durationMS = cycleDuration(hz, frames) };
}

static const double bandEdges[] = { 75, 250, 1000, 3900 };
static const double fineEdges[] = { 75, 125, 200, 315, 500, 800, 1250, 2000, 3900 };

static int bandIndex(double hz, const double *edges, size_t count) {
    for (size_t band = 0; band < count; ++band)
        if (hz >= edges[band] && hz < edges[band + 1]) return (int)band;
    return -1;
}

int nativeBand(double hz) {
    return bandIndex(hz, bandEdges, NativeBandCount);
}

int fineBand(double hz) {
    return bandIndex(hz, fineEdges, FineBandCount);
}

static Pulse separateBands(Mapper *mapper, const float *powers, double rms, Mapping mapping) {
    const bool refined = mapping == FineBands;
    const bool clear = mapping != NativeBands;
    const double *edges = refined ? fineEdges : bandEdges;
    const size_t bandCount = refined ? FineBandCount : NativeBandCount;
    const double binWidth = (double)AnalysisRate / SpectrumSize;
    Peak peaks[FineBandCount] = {0};
    double energies[FineBandCount] = {0};
    double strongest = 0, total = 0;

    // Assign interpolated maxima to one band each, including at crossover frequencies.
    for (size_t bin = (size_t)floor(edges[0] / binWidth);
         bin <= (size_t)ceil(edges[bandCount] / binWidth); ++bin) {
        const double left = powers[bin - 1], center = powers[bin], right = powers[bin + 1];
        const int energyBand = bandIndex(bin * binWidth, edges, bandCount);
        if (energyBand >= 0) energies[energyBand] += center;
        if (center < left || center <= right) continue;
        const double offset = (left - right) / (2 * (left + right - 2 * center));
        const double hz = (bin + offset) * binWidth;
        const int band = bandIndex(hz, edges, bandCount);
        if (band >= 0 && center > peaks[band].score) {
            peaks[band] = (Peak){ hz, center };
            strongest = fmax(strongest, center);
        }
    }
    for (size_t band = 0; band < bandCount; ++band) total += energies[band];

    double shares[FineBandCount] = {0};
    const double drive = clear ? fmin(MOTOR_MAX_STRENGTH, 2.35 * pow(rms - 0.003, 0.37)) :
                                fmin(MOTOR_MAX_STRENGTH, 1.68 * pow(rms - 0.003, 0.39));
    const double balance[] = { 1.18, 1.10, 0.82 };
    for (size_t band = 0; band < bandCount; ++band) {
        if (peaks[band].score <= fmax(0.000001, strongest * 0.005) ||
            energies[band] < total * 0.004) continue;
        const double gain = balance[nativeBand(peaks[band].hz)];
        if (clear) {
            const double salience = peaks[band].score / strongest;
            if (salience < 0.017 || peaks[band].score < 0.055 * energies[band]) continue;
            shares[band] = gain * pow(salience, 0.67);
        } else {
            shares[band] = gain * pow(energies[band] / total, 0.40);
        }
    }

    // Collapse unresolved peaks either side of a crossover before selecting the loudest tones.
    if (refined) {
        for (size_t band = 1; band < bandCount; ++band) {
            if (shares[band - 1] <= 0 || shares[band] <= 0 ||
                peaks[band].hz - peaks[band - 1].hz >= 1.6 * AnalysisRate / PitchWindow) continue;
            shares[shares[band - 1] >= shares[band] ? band : band - 1] = 0;
        }
    }
    bool selected[FineBandCount] = {0};
    double sum = 0;
    for (size_t tone = 0; tone < BandCount; ++tone) {
        size_t winner = bandCount;
        for (size_t band = 0; band < bandCount; ++band) {
            if (!selected[band] && shares[band] > 0 &&
                (winner == bandCount || shares[band] > shares[winner])) winner = band;
        }
        if (winner == bandCount) break;
        selected[winner] = true;
        sum += shares[winner];
    }

    Pulse pulse = { .durationMS = 1000.0 * Slice / Rate };
    if (sum <= 0) {
        memset(mapper->bandLevel, 0, sizeof(mapper->bandLevel));
        memset(mapper->bandHz, 0, sizeof(mapper->bandHz));
        return pulse;
    }
    double levelSum = 0;
    for (size_t band = 0; band < bandCount; ++band) {
        if (!selected[band]) {
            mapper->bandHz[band] = mapper->bandLevel[band] = 0;
            continue;
        }
        const double hz = peaks[band].hz;
        double *frequency = &mapper->bandHz[band];
        double *level = &mapper->bandLevel[band];
        *frequency = *frequency > 0 && distance(hz, *frequency) < 0.07 ?
                         0.68 * hz + 0.32 * *frequency : hz;
        double target = drive * shares[band] / sum;
        *level += (target > *level ? 0.76 : 0.52) * (target - *level);
        pulse.tones[pulse.count++] = (Tone){ *frequency, *level };
        levelSum += *level;
    }
    if (levelSum > MOTOR_MAX_STRENGTH) {
        for (size_t tone = 0; tone < pulse.count; ++tone)
            pulse.tones[tone].level *= MOTOR_MAX_STRENGTH / levelSum;
    }
    return pulse;
}

typedef struct { double hz, power; bool prominent; } SpectrumPeak;

static int comparePeakPower(const void *a, const void *b) {
    const double left = ((const SpectrumPeak *)a)->power, right = ((const SpectrumPeak *)b)->power;
    return left < right ? 1 : left > right ? -1 : 0;
}

static int compareFrequency(const void *a, const void *b) {
    const double left = ((const Tone *)a)->hz, right = ((const Tone *)b)->hz;
    return left > right ? 1 : left < right ? -1 : 0;
}

static size_t appendSpectrumPeaks(Mapper *mapper, SpectrumPeak *peaks, unsigned window,
                                  double minimumHz, double maximumHz, bool attack, size_t hopFrames) {
    const size_t length = window == 0 ? LowPitchWindow : attack ? AttackWindow : PitchWindow;
    const float *weights = window == 0 ? lowHann : attack ? attackHann : hann;
    const double binWidth = (double)AnalysisRate / SpectrumSize;
    const double phaseHop = 2 * M_PI * (hopFrames / (double)Decimation) / AnalysisRate;
    float real[SpectrumSize] = {0}, imag[SpectrumSize] = {0};
    vDSP_vmul(mapper->history + LowPitchWindow - length, 1, weights, 1, real, 1, length);
    DSPSplitComplex bins = { .realp = real, .imagp = imag };
    vDSP_fft_zip(fft, &bins, 1, SpectrumBits, FFT_FORWARD);
    float powers[TrackingBins];
    vDSP_zvmags(&bins, 1, powers, 1, TrackingBins);

    size_t count = 0;
    for (size_t bin = (size_t)floor(minimumHz / binWidth);
         bin <= (size_t)ceil(maximumHz / binWidth); ++bin) {
        const double left = powers[bin - 1], center = powers[bin], right = powers[bin + 1];
        if (center <= 0.000001 || center < left || center <= right) continue;
        const double offset = (left - right) / (2 * (left + right - 2 * center));
        double hz = (bin + offset) * binWidth;
        const double oldReal = mapper->previousReal[window][bin];
        const double oldImag = mapper->previousImag[window][bin];
        const double previousPower = oldReal * oldReal + oldImag * oldImag;
        if (!attack && mapper->spectrumReady && previousPower > 0.17 * center && previousPower < 5 * center) {
            // Phase advance between adjacent windows refines the interpolated peak.
            // Reject it on attacks or when two nearby peaks swap places.
            const double difference = atan2((double)imag[bin] * oldReal - (double)real[bin] * oldImag,
                                            (double)real[bin] * oldReal + (double)imag[bin] * oldImag);
            const double tracked = bin * binWidth +
                remainder(difference - phaseHop * bin * binWidth, 2 * M_PI) / phaseHop;
            if (fabs(tracked - hz) < 0.8 * binWidth) hz = 0.85 * tracked + 0.15 * hz;
        }
        // Let small estimation errors at the two nominal endpoints through.
        if (hz >= minimumHz - 0.5 && hz <= maximumHz + 0.5) {
            const double normalizedPower = center / ((length - 1.0) * (length - 1.0));
            double surroundingPower = 0;
            unsigned neighbors = 0;
            for (size_t offset = 5; offset <= 8; ++offset) {
                if (bin >= offset) { surroundingPower += powers[bin - offset]; ++neighbors; }
                if (bin + offset < TrackingBins) { surroundingPower += powers[bin + offset]; ++neighbors; }
            }
            const bool prominent = neighbors && center * neighbors >= 5 * surroundingPower;
            peaks[count++] = (SpectrumPeak){ hz, normalizedPower, prominent };
        }
    }
    memcpy(mapper->previousReal[window], real, sizeof(mapper->previousReal[window]));
    memcpy(mapper->previousImag[window], imag, sizeof(mapper->previousImag[window]));
    return count;
}

static void smoothSustainedTones(Mapper *mapper, Pulse *pulse) {
    double total = 0, limit = 0;
    for (size_t i = 0; i < pulse->count; ++i) {
        Tone *tone = &pulse->tones[i];
        limit += tone->level;
        if (!pulse->attack) {
            const double window = fmax(1.2, tone->hz * 0.014);
            size_t nearest = mapper->trackedCount;
            double best = window;
            for (size_t j = 0; j < mapper->trackedCount; ++j) {
                const double difference = fabs(tone->hz - mapper->trackedHz[j]);
                if (difference < best) {
                    nearest = j;
                    best = difference;
                }
            }
            if (nearest < mapper->trackedCount) {
                const double oldLevel = mapper->trackedLevel[nearest];
                tone->hz = 0.60 * tone->hz + 0.40 * mapper->trackedHz[nearest];
                tone->level = oldLevel + (tone->level > oldLevel ? 0.58 : 0.46) * (tone->level - oldLevel);
            }
        }
        total += tone->level;
    }
    const double scale = total > limit ? limit / total : 1;
    for (size_t i = 0; i < pulse->count; ++i) {
        pulse->tones[i].level *= scale;
        mapper->trackedHz[i] = pulse->tones[i].hz;
        mapper->trackedLevel[i] = pulse->tones[i].level;
    }
    mapper->trackedCount = pulse->count;
}

static double estimatePeriod(const Mapper *mapper) {
    enum { Step = 4, Samples = 240, FirstLag = 20, LastLag = 75 };
    const float *history = mapper->history + LowPitchWindow - Step * Samples;
    double correlations[LastLag + 1] = {0}, best = 0;
    for (size_t lag = FirstLag; lag <= LastLag; ++lag) {
        double dot = 0, left = 0, right = 0;
        for (size_t i = lag; i < Samples; ++i) {
            const double a = history[Step * i], b = history[Step * (i - lag)];
            dot += a * b; left += a * a; right += b * b;
        }
        correlations[lag] = dot / fmax(sqrt(left * right), 1e-10);
        if (lag > FirstLag && correlations[lag - 1] > correlations[lag])
            best = fmax(best, correlations[lag - 1]);
    }
    if (best < 0.70) return 0;
    for (size_t lag = FirstLag + 1; lag < LastLag; ++lag) {
        const double a = correlations[lag - 1], b = correlations[lag], c = correlations[lag + 1];
        if (b < best - 0.07 || b <= a || b < c) continue;
        double offset = 0.5 * (a - c) / (a + c - 2 * b);
        return (double)AnalysisRate / (Step * (lag + offset));
    }
    return 0;
}

static bool voiceResonances(Mapper *mapper, const SpectrumPeak *peaks, size_t count, Pulse *pulse) {
    if (count < 4 || pulse->attack) return false;
    const double fundamental = estimatePeriod(mapper);
    if (fundamental <= 0) return false;

    unsigned harmonics = 0;
    double harmonicEnergy = 0, energy = 0;
    for (size_t i = 0; i < count && peaks[i].power >= 0.012 * peaks[0].power; ++i) {
        const double hz = peaks[i].hz;
        energy += peaks[i].power;
        if (hz >= 0.9 * fundamental && fabs(remainder(hz, fundamental)) < fmin(18, 0.16 * fundamental)) {
            ++harmonics;
            harmonicEnergy += peaks[i].power;
        }
    }
    if (harmonics < 4 || harmonicEnergy < 0.82 * energy) return false;

    enum { Order = 14, Samples = 384 };
    const float *history = mapper->history + LowPitchWindow - 2 * Samples;
    double voiced[Samples], r[Order + 1] = {0}, coefficients[Order + 1] = {1};
    for (size_t i = 0; i < Samples; ++i) {
        const double previous = i ? history[2 * (i - 1)] : history[0];
        voiced[i] = (history[2 * i] - 0.94 * previous) *
                    (0.54 - 0.46 * cos(2 * M_PI * i / (Samples - 1)));
    }
    for (size_t lag = 0; lag <= Order; ++lag)
        for (size_t i = lag; i < Samples; ++i) r[lag] += voiced[i] * voiced[i - lag];
    double error = r[0] * 1.001;
    for (size_t order = 1; order <= Order; ++order) {
        double residual = r[order];
        for (size_t j = 1; j < order; ++j) residual += coefficients[j] * r[order - j];
        if (error < 1e-9) return false;
        const double reflection = -residual / error;
        if (fabs(reflection) >= 1) return false;
        double next[Order + 1];
        memcpy(next, coefficients, sizeof(next));
        for (size_t j = 1; j < order; ++j) next[j] += reflection * coefficients[order - j];
        next[order] = reflection;
        memcpy(coefficients, next, sizeof(next));
        error *= 1 - reflection * reflection;
    }

    const double limits[][2] = {{260, 1000}, {1050, 2900}};
    SpectrumPeak selected[2] = {0};
    for (size_t formant = 0; formant < 2; ++formant) {
        double bestScore = 0;
        for (size_t i = 0; i < count && peaks[i].power >= 0.008 * peaks[0].power; ++i) {
            const double hz = peaks[i].hz;
            if (hz < limits[formant][0] || hz > limits[formant][1] ||
                fabs(remainder(hz, fundamental)) >= fmin(18, 0.16 * fundamental)) continue;
            const double angle = 2 * M_PI * hz / (AnalysisRate / 2);
            double re = 1, im = 0;
            for (size_t k = 1; k <= Order; ++k) {
                re += coefficients[k] * cos(k * angle);
                im -= coefficients[k] * sin(k * angle);
            }
            double score = sqrt(peaks[i].power) / fmax(0.06, hypot(re, im));
            if (mapper->voiceFormants[formant] > 0 &&
                fabs(hz - mapper->voiceFormants[formant]) < 0.50 * fundamental) score *= 1.25;
            if (score > bestScore) { bestScore = score; selected[formant] = peaks[i]; }
        }
        if (!selected[formant].hz) return false;
    }

    double strength = 0;
    for (size_t i = 0; i < pulse->count; ++i) strength += pulse->tones[i].level;
    double low = 0, lowHz = 0;
    for (size_t i = 0; i < pulse->count; ++i) {
        if (pulse->tones[i].hz < 240 && pulse->tones[i].level > low) {
            low = pulse->tones[i].level;
            lowHz = pulse->tones[i].hz;
        }
    }
    low = fmin(low, strength * 0.24);
    pulse->count = 0;
    if (low > 0) pulse->tones[pulse->count++] = (Tone){lowHz, low};
    for (size_t i = 0; i < 2; ++i) {
        mapper->voiceFormants[i] = selected[i].hz;
        pulse->tones[pulse->count++] = (Tone){selected[i].hz, (strength - low) * 0.50};
    }
    pulse->periodHz = fundamental;
    return true;
}

static Pulse mapSpectrum(Mapper *mapper, double rms, bool focused, bool attack, size_t hopFrames) {
    const double brightStart = 1000;
    SpectrumPeak peaks[SpectrumSize / 4];
    size_t count = appendSpectrumPeaks(mapper, peaks, 0, 40, 230, false, hopFrames);
    count += appendSpectrumPeaks(mapper, peaks + count, 1, 175, 3900, attack, hopFrames);
    mapper->spectrumReady = !attack;
    Pulse pulse = { .durationMS = 1000.0 * Slice / Rate, .attack = attack, .smooth = focused, .analysisFrames = (unsigned)hopFrames };
    if (!count) { if (focused) mapper->trackedCount = 0; return pulse; }

    qsort(peaks, count, sizeof(*peaks), comparePeakPower);
    const double strongest = peaks[0].power;
    const double minimum = (focused ? (attack ? 0.006 : 0.008) : 0.0032) * strongest;
    const double brightFloor = fmax(0.00000020, 0.00010 * strongest);
    bool bassDominant = false;
    for (size_t i = 0; i < count && peaks[i].power >= 0.25 * strongest; ++i) {
        if (peaks[i].hz < 250) { bassDominant = true; break; }
    }

    double sum = 0, bright = 0;
    // Give distinct upper peaks space in commands dominated by bass.
    const size_t toneLimit = focused ? (attack ? 5 : 4) : MotorToneCapacity;
    for (unsigned pass = bassDominant || attack ? 0 : 1; pass < 2; ++pass) {
        const size_t limit = pass == 0 ? (focused ? (attack ? 2 : 1) : 3) : toneLimit;
        for (size_t i = 0; i < count && pulse.count < limit; ++i) {
            const SpectrumPeak peak = peaks[i];
            if (pass == 0) {
                if (peak.power < brightFloor) break;
                if (peak.hz < brightStart || !peak.prominent) continue;
            } else if (peak.power < minimum) {
                break;
            }

            bool overlaps = false;
            for (size_t j = 0; j < pulse.count; ++j) {
                const double hz = pulse.tones[j].hz;
                const double spacing = hz < 230 && peak.hz < 230 ? 24 : attack ? 65 : 42;
                if (fabs(peak.hz - hz) < spacing) { overlaps = true; break; }
            }
            if (overlaps) continue;

            // Use a gradual treble shelf to improve audibility without moving the pitch.
            const double treble = fmax(0, fmin(1, (peak.hz - 700) / 1400));
            const double level = sqrt(peak.power) * (1 + 0.48 * treble);
            pulse.tones[pulse.count++] = (Tone){ peak.hz, level };
            sum += level;
            if (peak.hz >= brightStart) bright += level;
        }
    }
    const double drive = fmin(MOTOR_MAX_STRENGTH, 2.58 * pow(rms - 0.003, 0.37));
    const double minimumBrightShare = 0.25 + 0.13 * fmin(1, bright / (0.065 * sum));
    const bool protectBright = bassDominant && bright > 0 && bright < minimumBrightShare * sum;
    for (size_t i = 0; i < pulse.count; ++i) {
        Tone *tone = &pulse.tones[i];
        double scale = 1 / sum;
        if (protectBright) {
            scale = tone->hz >= brightStart ? minimumBrightShare / bright :
                    (1 - minimumBrightShare) / (sum - bright);
        }
        const double low = fmax(0, fmin(1, (350 - tone->hz) / 200));
        // Apply the cut after allocation so a bass-only signal is also softened.
        tone->level *= drive * scale * (1 - 0.13 * low);
    }
    qsort(pulse.tones, pulse.count, sizeof(*pulse.tones), compareFrequency);
    if (focused) {
        if (!voiceResonances(mapper, peaks, count, &pulse) && !attack)
            memset(mapper->voiceFormants, 0, sizeof(mapper->voiceFormants));
        smoothSustainedTones(mapper, &pulse);
    }
    return pulse;
}

static Pulse mapMelody(Mapper *mapper, const Frame *frames, size_t frameCount, Mapping mapping) {
    const bool native = mapping <= NativeBands;
    const bool focus = mapping == Focus || mapping == Detail;
    const bool detail = mapping == Detail;
    pthread_once(&spectralSetup, prepareSpectrum);
    if (!fft) return frameCount == Slice ? mapBands(mapper, frames, FixedBands) : (Pulse){0};
    const size_t shift = frameCount / Decimation;
    memmove(mapper->history, mapper->history + shift, (LowPitchWindow - shift) * sizeof(float));
    double power = 0, upperPower = 0;
    for (size_t i = 0; i < shift; ++i) {
        double average = 0;
        for (size_t j = 0; j < Decimation; ++j) {
            double sample = mono(frames[i * Decimation + j]);
            power += sample * sample;
            if (mapping == FocusedSpectrum) {
                mapper->attackLowpass += 0.17 * (sample - mapper->attackLowpass);
                const double upper = sample - mapper->attackLowpass;
                upperPower += upper * upper;
            }
            mapper->lowpass += 0.46 * (sample - mapper->lowpass);
            average += mapper->lowpass;
        }
        mapper->history[LowPitchWindow - shift + i] = average / Decimation;
    }

    const double rms = sqrt(power / frameCount);
    const double upper = sqrt(upperPower / frameCount);
    const bool attack = mapping == FocusedSpectrum && upper > fmax(0.012, 0.13 * rms) &&
                        upper > 2.20 * mapper->upperEnvelope && upper > 1.60 * mapper->upperPrevious;
    mapper->upperEnvelope += (0.15 * frameCount / Slice) * (upper - mapper->upperEnvelope);
    mapper->upperPrevious = upper;
    if (rms < 0.003) {
        if (native) {
            if (mapping <= Spectrum) mapper->spectrumReady = false;
            if (mapping == FocusedSpectrum) mapper->trackedCount = 0;
            memset(mapper->bandLevel, 0, sizeof(mapper->bandLevel));
            memset(mapper->bandHz, 0, sizeof(mapper->bandHz));
            return (Pulse){0};
        }
        const unsigned subdivision = detail ? 2 : 1;
        if (++mapper->silentSlices == 2 * subdivision) {
            mapper->strength = mapper->primaryHz = mapper->secondaryHz = mapper->pendingHz = 0;
            mapper->pendingSlices = mapper->pitchedSlices = 0;
        }
        if (mapper->silentSlices >= 10 * subdivision) {
            mapper->silentSlices = 10 * subdivision;
            mapper->registerScale = 0;
        }
        return (Pulse){0};
    }
    mapper->silentSlices = 0;
    if (mapping <= Spectrum) return mapSpectrum(mapper, rms, mapping == FocusedSpectrum, attack, frameCount);
    const double target = detail ? fmin(MOTOR_MAX_STRENGTH, 1.72 * pow(rms - 0.003, 0.36)) :
                          fmin(focus ? 0.80 : 0.72, (focus ? 1.26 : 1.08) * pow(rms - 0.003, 0.40));
    const double smoothing = detail ? (target > mapper->strength ? 0.66 : 0.30) :
                                      (target > mapper->strength ? 0.75 : 0.36);
    mapper->strength += smoothing * (target - mapper->strength);

    float real[SpectrumSize] = {0}, imag[SpectrumSize] = {0};
    vDSP_vmul(mapper->history + LowPitchWindow - PitchWindow, 1, hann, 1, real, 1, PitchWindow);
    DSPSplitComplex bins = { .realp = real, .imagp = imag };
    vDSP_fft_zip(fft, &bins, 1, SpectrumBits, FFT_FORWARD);
    float powers[SpectrumSize / 2];
    vDSP_zvmags(&bins, 1, powers, 1, SpectrumSize / 2);
    if (native) return separateBands(mapper, powers, rms, mapping);

    // Interpolate the spectral maxima so motor frequencies are independent of FFT bin spacing.
    const double binWidth = (double)AnalysisRate / SpectrumSize;
    Peak peaks[SpectrumSize / 4];
    size_t count = 0;
    Peak strongest = {0}, continuing = {0};
    for (size_t bin = (size_t)ceil(85 / binWidth); bin <= (size_t)(3200 / binWidth); ++bin) {
        const double left = powers[bin - 1], center = powers[bin], right = powers[bin + 1];
        if (center < left || center <= right || center <= 0.000001) continue;
        const double ratio = (left - right) / (2 * (left + right - 2 * center));
        const double hz = (bin + ratio) * binWidth;
        const double audibleWeight = fmin(1.25, sqrt(hz / 240));
        Peak peak = { hz, sqrt(center) * audibleWeight };
        peaks[count++] = peak;
        if (peak.score > strongest.score) strongest = peak;
        if (mapper->primaryHz && distance(hz, mapper->primaryHz) < 0.09 && peak.score > continuing.score)
            continuing = peak;
    }
    if (!count) return (Pulse){0};

    if (focus) {
        const unsigned warmup = detail ? 3 : 2;
        if (mapper->pitchedSlices < warmup && ++mapper->pitchedSlices < warmup) return (Pulse){0};
        const Peak lead = chooseLead(peaks, count, powers, binWidth, strongest, mapper);
        if (continuing.score) {
            // Compare the old note and the candidate on the same harmonic scale.
            const double hz = continuing.hz;
            continuing.score = (harmonicMagnitude(powers, hz, binWidth)
                + 0.56 * harmonicMagnitude(powers, 2 * hz, binWidth)
                + 0.43 * harmonicMagnitude(powers, 3 * hz, binWidth)
                + 0.25 * harmonicMagnitude(powers, 4 * hz, binWidth))
                * fmin(1.14, sqrt(hz / 210));
        }
        Pulse pulse = focusedPulse(mapper, lead, continuing, frameCount);
        if (detail) {
            const double primary = pulse.tones[0].hz;
            const double original = mapper->primaryHz;
            const double fundamental = harmonicMagnitude(powers, original, binWidth);
            Peak overtone = {0};
            for (unsigned harmonic = 2; harmonic <= 4; ++harmonic) {
                double hz = primary * harmonic;
                if (hz > 3550) break;
                double magnitude = harmonicMagnitude(powers, original * harmonic, binWidth);
                if (magnitude > overtone.score) overtone = (Peak){ hz, magnitude };
            }
            if (overtone.score > 0.16 * fmax(fundamental, strongest.score)) {
                const double share = fmin(0.23, 0.21 * overtone.score / fmax(fundamental, overtone.score));
                pulse.tones[0].level *= 1 - share;
                pulse.tones[pulse.count++] = (Tone){ overtone.hz, mapper->strength * share };
            }
        }
        return pulse;
    }

    mapper->primaryHz = followPrimary(mapper, strongest, continuing);
    Peak secondary = {0};
    const double primary = motorFrequency(mapper->primaryHz);
    for (size_t i = 0; i < count; ++i) {
        const double hz = motorFrequency(peaks[i].hz);
        if (distance(hz, primary) > 0.16 && peaks[i].score > secondary.score)
            secondary = (Peak){ hz, peaks[i].score };
    }

    Pulse pulse = { .tones = {{ primary, mapper->strength }}, .count = 1 };
    if (secondary.score > 0.23 * strongest.score) {
        if (mapper->secondaryHz && distance(secondary.hz, mapper->secondaryHz) < 0.12)
            secondary.hz = 0.70 * secondary.hz + 0.30 * mapper->secondaryHz;
        mapper->secondaryHz = secondary.hz;
        const double mix = fmin(0.30, 0.31 * secondary.score / strongest.score);
        pulse.tones[0].level *= 1 - mix;
        pulse.tones[pulse.count++] = (Tone){ secondary.hz, mapper->strength * mix };
    } else {
        mapper->secondaryHz = 0;
    }
    return pulse;
}

Pulse mapPCM(Mapper *mapper, const Frame frames[Slice], Mapping mapping) {
    return mapping <= NativeBands || mapping == Focus || mapping == Melody ? mapMelody(mapper, frames, Slice, mapping) : mapBands(mapper, frames, mapping);
}

Pulse mapRealtime(Mapper *mapper, const Frame frames[RealtimeFrames]) {
    return mapMelody(mapper, frames, RealtimeFrames, FocusedSpectrum);
}

size_t mapDetail(Mapper *mapper, const Frame frames[Slice], Pulse pulses[2]) {
    pulses[0] = mapMelody(mapper, frames, DetailFrames, Detail);
    pulses[1] = mapMelody(mapper, frames + DetailFrames, DetailFrames, Detail);
    Pulse *first = &pulses[0], *second = &pulses[1];

    // Join adjacent estimates only if they describe the same sustained note and timbre.
    if (first->count == 0 || first->count != second->count) return 2;
    for (size_t tone = 0; tone < first->count; ++tone) {
        if (distance(first->tones[tone].hz, second->tones[tone].hz) > 0.026 ||
            fabs(first->tones[tone].level - second->tones[tone].level) > 0.095)
            return 2;
    }
    for (size_t tone = 0; tone < first->count; ++tone) {
        first->tones[tone].hz = 0.5 * (first->tones[tone].hz + second->tones[tone].hz);
        first->tones[tone].level = 0.5 * (first->tones[tone].level + second->tones[tone].level);
    }
    first->durationMS = cycleDuration(first->tones[0].hz, Slice);
    return 1;
}

void removeBass(Pulse *pulse, double cutoffHz) {
    size_t remaining = 0;
    for (size_t i = 0; i < pulse->count; ++i) {
        if (pulse->tones[i].hz >= cutoffHz)
            pulse->tones[remaining++] = pulse->tones[i];
    }
    pulse->count = remaining;
}

static size_t strongestTone(const Pulse *pulse) {
    size_t index = 0;
    for (size_t i = 1; i < pulse->count; ++i)
        if (pulse->tones[i].level > pulse->tones[index].level) index = i;
    return index;
}

void preparePulseTiming(PulseTiming *timing, Pulse *pulse) {
    bool stable = !pulse->attack && pulse->count > 0 && pulse->count == timing->previous.count;
    for (size_t i = 0; stable && i < pulse->count; ++i) {
        const Tone last = timing->previous.tones[i], now = pulse->tones[i];
        stable = distance(now.hz, last.hz) <= 0.025 && fabs(now.level - last.level) <= 0.085;
    }
    if (!stable && pulse->smooth && !pulse->attack && pulse->count && timing->previous.count) {
        const Tone now = pulse->tones[strongestTone(pulse)];
        const Tone last = timing->previous.tones[strongestTone(&timing->previous)];
        double total = 0;
        for (size_t i = 0; i < pulse->count; ++i) total += pulse->tones[i].level;
        stable = now.level >= 0.57 * total && distance(now.hz, last.hz) <= 0.018 &&
                 fabs(now.level - last.level) <= 0.09;
    }
    const unsigned stableTarget = pulse->analysisFrames ? 2 * Slice / pulse->analysisFrames : 2;
    timing->stableFrames = stable && timing->stableFrames < stableTarget ? timing->stableFrames + 1 :
                           stable ? stableTarget : 0;
    timing->previous = *pulse;

    if (!pulse->count) return;
    if (timing->stableFrames >= stableTarget) {
        if (pulse->smooth) {
            const double hz = pulse->periodHz > 0 ? pulse->periodHz : pulse->tones[strongestTone(pulse)].hz;
            pulse->durationMS = cycleDuration(hz, Rate * MOTOR_MAX_PULSE_MS / 1000);
        } else {
            pulse->durationMS = pulse->count == 1 ? cycleDuration(pulse->tones[0].hz, 2 * Slice) : 30;
        }
    } else if (pulse->count == 1 && pulse->tones[0].hz >= 300) {
        pulse->durationMS = cycleDuration(pulse->tones[0].hz, Slice);
    }
    if (pulse->tones[0].hz > 0 && pulse->tones[0].hz < 67)
        pulse->durationMS = fmax(pulse->durationMS, 1000 / pulse->tones[0].hz);
}

bool holdStablePulse(PulseTiming *timing, Pulse *pulse) {
    const bool holding = timing->holding;
    timing->holding = false;
    preparePulseTiming(timing, pulse);
    if (holding || !pulse->count) return false;
    timing->holding = timing->stableFrames >= 2;
    return true;
}
