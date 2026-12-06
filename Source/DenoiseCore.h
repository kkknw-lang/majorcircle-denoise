/**
 * MajorCircle Denoise v3 — streaming spectral noise reduction, tuned for hiss in
 * finished mixes.
 *
 * 2048/512 Hann STFT, with:
 *  - Noise estimate: either Auto (minimum statistics: the bias-compensated
 *    minimum of each bin's smoothed power over the last MIN_WINDOW_SECONDS,
 *    then median-smoothed across frequency) or a Learned profile captured from a
 *    noise-only passage. Auto starts from the very first non-silent frame and
 *    can only fall quickly, so it is usable at once and settles within a second.
 *  - Gain rule: Wiener gain from a decision-directed a-priori SNR (Ephraim &
 *    Malah), raised wherever the noise is already masked by the music (a
 *    Bark-band spreading model), so only audible noise is removed and the
 *    music underneath is left alone.
 *  - Gain smoothing across neighbouring bins and over time (fast open, slow close).
 *  - Per-band reduction depth (NUM_BANDS bands, log-frequency interpolated).
 *  - Gains are linked across channels (max per bin) so the stereo image holds.
 *
 * History: v1 ported the website's denoise.js (gate under a 15-32th percentile
 * floor: too weak). v2 used a bias-corrected 20th percentile over 8 s with a
 * plain Wiener gain; on real mixes that over-estimated the noise inside the music
 * and took 2-5 dB off the music itself while leaving hiss audible.
 *
 * No JUCE dependency, so it can be unit-tested on any machine.
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <vector>

namespace mcd
{

constexpr int FRAME_SIZE = 2048;
constexpr int HOP_SIZE = 512; // 75% overlap
constexpr int NUM_BINS = FRAME_SIZE / 2 + 1;
constexpr int MAX_CHANNELS = 2;
constexpr int NUM_BANDS = 10;
constexpr double BAND_FREQS[NUM_BANDS] = { 40.0, 100.0, 250.0, 600.0, 1200.0, 2500.0, 5000.0, 8000.0, 12000.0, 16000.0 };

// Frames quieter than this (RMS) are digital silence -- e.g. what Logic feeds a plugin
// while the transport is stopped -- and do not update the Auto estimate. Otherwise
// silence would read as a zero noise floor.
constexpr double SILENCE_RMS_DB = -100.0;
constexpr double MIN_LEARN_SECONDS = 0.25; // a learned profile needs at least this much audio

constexpr int NUM_BARK_BANDS = 26;

/** Iterative radix-2 Cooley-Tukey FFT, in place (port of fft.js, with tables). */
class FFT
{
public:
    explicit FFT (int n) : size (n), cosTable ((size_t) n / 2), sinTable ((size_t) n / 2), rev ((size_t) n)
    {
        for (int k = 0; k < n / 2; ++k)
        {
            cosTable[(size_t) k] = std::cos (-2.0 * M_PI * k / n);
            sinTable[(size_t) k] = std::sin (-2.0 * M_PI * k / n);
        }
        for (int i = 1, j = 0; i < n; ++i)
        {
            int bit = n >> 1;
            for (; j & bit; bit >>= 1)
                j ^= bit;
            j ^= bit;
            rev[(size_t) i] = j;
        }
    }

    void forward (double* re, double* im) const
    {
        for (int i = 1; i < size; ++i)
            if (i < rev[(size_t) i])
            {
                std::swap (re[i], re[rev[(size_t) i]]);
                std::swap (im[i], im[rev[(size_t) i]]);
            }

        for (int len = 2; len <= size; len <<= 1)
        {
            const int half = len >> 1;
            const int step = size / len;
            for (int start = 0; start < size; start += len)
                for (int k = 0; k < half; ++k)
                {
                    const int a = start + k, b = a + half;
                    const double wr = cosTable[(size_t) (k * step)], wi = sinTable[(size_t) (k * step)];
                    const double vr = re[b] * wr - im[b] * wi;
                    const double vi = re[b] * wi + im[b] * wr;
                    re[b] = re[a] - vr;
                    im[b] = im[a] - vi;
                    re[a] += vr;
                    im[a] += vi;
                }
        }
    }

    /** Inverse FFT, in place (includes 1/N scaling). */
    void inverse (double* re, double* im) const
    {
        for (int i = 0; i < size; ++i)
            im[i] = -im[i];
        forward (re, im);
        for (int i = 0; i < size; ++i)
        {
            re[i] /= size;
            im[i] = -im[i] / size;
        }
    }

private:
    int size;
    std::vector<double> cosTable, sinTable;
    std::vector<int> rev;
};

struct Params
{
    double thresholdDb = 3.0;  // how far above the noise estimate a bin must be to count as signal
    double reductionDb = 30.0; // maximum attenuation of noise
    double smoothing = 50.0;   // 0..100: higher = fewer artefacts, slower response
    std::array<double, NUM_BANDS> bandAmount { 100, 100, 100, 100, 100, 100, 100, 100, 100, 100 }; // % of reductionDb
    bool useLearned = false;
    bool learning = false;
    bool noiseOnly = false; // output the removed part instead
};

/** Internal algorithm settings. Fixed in the plugin; the offline evaluation sweeps them. */
struct Tuning
{
    double minWindowSeconds = 2.0;  // minimum-statistics search window
    double psdSmoothing = 0.8;      // per-frame smoothing of the power before taking minima
    double minBias = 0.0;           // E|N|^2 / E[min]; 0 = automatic (calibrated on white noise, see prepare())
    double noiseMedianOctaves = 0.33; // width of the across-frequency smoothing of the Auto estimate (0 = off)
    double noiseFreqPercentile = 50.0; // percentile taken across that width (50 = median; lower finds the gaps between harmonics)
    // Hiss is broadband and smooth, but in a full mix the low end is never quiet enough
    // to see it, so the raw estimate there is the music itself. Below the reference
    // band (whose median level is trusted) the Auto estimate may rise by at most this
    // slope (dB/octave) going down in frequency; < 0 disables.
    double maxTiltDbPerOctave = 1.5;
    double tiltReferenceHz = 4000.0; // reference band: one octave up from here
    bool masking = true;
    double maskOffsetDb = 20.0;     // masking threshold sits this far below the spread music energy
};

/** Spectrum snapshot for the editor (powers, averaged over channels). */
struct Analysis
{
    std::array<float, NUM_BINS> input {}, output {}, threshold {};
    bool hasThreshold = false;
};

/** Up to MAX_CHANNELS of linked streaming denoising. Latency is FRAME_SIZE samples. */
class Denoiser
{
public:
    Denoiser() : fft (FRAME_SIZE) {}

    Tuning tuning;

    void prepare (double newSampleRate, int newNumChannels)
    {
        sampleRate = newSampleRate;
        numChannels = std::clamp (newNumChannels, 1, MAX_CHANNELS);

        // Periodic Hann: with 75% overlap the squared windows sum to exactly 1.5.
        window.resize (FRAME_SIZE);
        for (int i = 0; i < FRAME_SIZE; ++i)
            window[(size_t) i] = 0.5 - 0.5 * std::cos (2.0 * M_PI * i / FRAME_SIZE);

        const double framesPerSecond = sampleRate / HOP_SIZE;
        subWindowFrames = std::max (1, (int) std::lround (tuning.minWindowSeconds * framesPerSecond / NUM_SUBWINDOWS));
        // The minimum of more frames sits lower. Fitted to white-noise calibration runs at
        // 44.1/48/88.2/96 kHz with the default tuning (3.34 / 3.37 / 3.73 / 3.79).
        minBias = tuning.minBias > 0.0 ? tuning.minBias
                                       : 0.214 + 0.603 * std::log ((double) subWindowFrames * NUM_SUBWINDOWS);
        minLearnFrames = std::max (4, (int) std::lround (MIN_LEARN_SECONDS * framesPerSecond));

        for (int b = 0; b < NUM_BINS; ++b)
        {
            const double f = b * sampleRate / FRAME_SIZE;

            // Position on the band axis (0 .. NUM_BANDS-1), interpolated in log frequency.
            double pos = 0.0;
            if (f >= BAND_FREQS[NUM_BANDS - 1])
                pos = NUM_BANDS - 1;
            else if (f > BAND_FREQS[0])
                for (int k = 0; k < NUM_BANDS - 1; ++k)
                    if (f < BAND_FREQS[k + 1])
                    {
                        pos = k + std::log (f / BAND_FREQS[k]) / std::log (BAND_FREQS[k + 1] / BAND_FREQS[k]);
                        break;
                    }
            bandPos[(size_t) b] = pos;

            // Critical band (Bark) of each bin, for the masking model.
            const double bark = 13.0 * std::atan (0.00076 * f) + 3.5 * std::atan ((f / 7500.0) * (f / 7500.0));
            barkOf[(size_t) b] = std::clamp ((int) bark, 0, NUM_BARK_BANDS - 1);

            // Largest allowed level below the reference band, relative to it (power ratio).
            if (b >= 1)
                tiltCap[(size_t) b] = std::pow (10.0, std::max (0.0, tuning.maxTiltDbPerOctave) * std::log2 (tuning.tiltReferenceHz / f) / 10.0);

            // Across-frequency median window for the Auto estimate.
            const double half = std::pow (2.0, tuning.noiseMedianOctaves / 2.0);
            medianLo[(size_t) b] = std::clamp (std::min ((int) std::floor (b / half), b - 2), 1, NUM_BINS - 1);
            medianHi[(size_t) b] = std::clamp (std::max ((int) std::ceil (b * half), b + 2), 1, NUM_BINS - 1);
        }

        refLo = std::clamp ((int) std::lround (tuning.tiltReferenceHz * FRAME_SIZE / sampleRate), 1, NUM_BINS - 1);
        refHi = std::clamp ((int) std::lround (2.0 * tuning.tiltReferenceHz * FRAME_SIZE / sampleRate), 1, NUM_BINS - 1);

        barkBins.fill (0);
        for (int b = 0; b < NUM_BINS; ++b)
            ++barkBins[(size_t) barkOf[(size_t) b]];

        // Schroeder spreading function between critical bands, as a power ratio.
        for (int i = 0; i < NUM_BARK_BANDS; ++i)
            for (int j = 0; j < NUM_BARK_BANDS; ++j)
            {
                const double dz = i - j + 0.474;
                const double db = 15.81 + 7.5 * dz - 17.5 * std::sqrt (1.0 + dz * dz);
                spreading[(size_t) i][(size_t) j] = std::pow (10.0, db / 10.0);
            }

        reset();
    }

    void reset()
    {
        for (auto& c : channels)
        {
            c.inBuf.fill (0.0f);
            c.outBuf.fill (0.0f);
            c.dryBuf.fill (0.0f);
            c.autoNoise.fill (0.0);
            c.cappedNoise.fill (0.0);
            c.prevCleanPower.fill (0.0);
            c.learnSum.fill (0.0);
            c.smoothedPower.fill (0.0);
            c.currentMin.fill (HUGE_VAL);
            for (auto& m : c.subwindowMin)
                m.fill (HUGE_VAL);
            c.subwindowFrame = 0;
            c.subwindowWrite = 0;
            c.started = false;
            c.medianReady = false;
            c.silent = true;
            c.framesSinceSilence = 0;
        }
        smoothedGain.fill (1.0);
        maskThreshold.fill (0.0);
        hopCount = 0;
        subwindowCounter = 0;
        medianSlice = 0;
        learnFrames = 0;
        wasLearning = false;
    }

    void setParams (const Params& p) { params = p; }

    /** Processes up to MAX_CHANNELS channels in place. */
    void process (float* const* samples, int numSamples)
    {
        const int nch = numChannels;
        for (int n = 0; n < numSamples; ++n)
        {
            for (int ch = 0; ch < nch; ++ch)
            {
                auto& c = channels[(size_t) ch];
                c.inBuf[(size_t) (FRAME_SIZE - HOP_SIZE + hopCount)] = samples[ch][n];
                const float wet = c.outBuf[(size_t) hopCount];
                samples[ch][n] = params.noiseOnly ? c.dryBuf[(size_t) hopCount] - wet : wet;
            }

            if (++hopCount == HOP_SIZE)
            {
                hopCount = 0;
                processFrame();
            }
        }
    }

    bool hasLearnedProfile() const { return learnedReady.load(); }

    /** Learned noise power per bin, per channel (empty if none). Message thread. */
    std::vector<float> getLearnedProfile() const
    {
        std::lock_guard<std::mutex> lock (profileMutex);
        if (! learnedReady.load())
            return {};
        std::vector<float> out ((size_t) MAX_CHANNELS * NUM_BINS);
        for (int ch = 0; ch < MAX_CHANNELS; ++ch)
            for (int b = 0; b < NUM_BINS; ++b)
                out[(size_t) (ch * NUM_BINS + b)] = (float) learnedProfile[(size_t) ch][(size_t) b];
        return out;
    }

    /** Restores a profile from getLearnedProfile() (e.g. from a saved project). Message thread. */
    void setLearnedProfile (const std::vector<float>& data)
    {
        std::lock_guard<std::mutex> lock (profileMutex);
        if (data.size() != (size_t) MAX_CHANNELS * NUM_BINS)
        {
            learnedReady = false;
            return;
        }
        for (int ch = 0; ch < MAX_CHANNELS; ++ch)
            for (int b = 0; b < NUM_BINS; ++b)
                learnedProfile[(size_t) ch][(size_t) b] = data[(size_t) (ch * NUM_BINS + b)];
        learnedReady = true;
    }

    void clearLearnedProfile()
    {
        std::lock_guard<std::mutex> lock (profileMutex);
        learnedReady = false;
    }

    /** Gains applied to the most recent frame (for tests and offline evaluation). */
    const std::array<double, NUM_BINS>& lastFrameGains() const { return finalGain; }

    /** Copies the latest spectrum snapshot. Returns false if the audio thread held it. */
    bool getAnalysis (Analysis& dest)
    {
        std::unique_lock<std::mutex> lock (analysisMutex, std::try_to_lock);
        if (! lock.owns_lock())
            return false;
        dest = analysis;
        return true;
    }

private:
    static constexpr int NUM_SUBWINDOWS = 8;

    struct Channel
    {
        std::array<float, FRAME_SIZE> inBuf {}, outBuf {};
        std::array<float, HOP_SIZE> dryBuf {};
        std::array<double, FRAME_SIZE> re {}, im {};
        std::array<double, NUM_BINS> power {}, autoNoise {}, cappedNoise {}, prevCleanPower {}, learnSum {};

        // Minimum statistics.
        std::array<double, NUM_BINS> smoothedPower {}, currentMin {}, rawNoise {};
        std::array<std::array<double, NUM_BINS>, NUM_SUBWINDOWS> subwindowMin {};
        int subwindowFrame = 0, subwindowWrite = 0;
        bool started = false;     // has heard non-silent audio
        bool medianReady = false; // every bin's median has been computed once
        bool silent = true;
        int framesSinceSilence = 0; // frames after silence still contain part of it
    };

    void processFrame()
    {
        const int nch = numChannels;

        for (int ch = 0; ch < nch; ++ch)
        {
            auto& c = channels[(size_t) ch];
            double energy = 0.0;
            for (int i = 0; i < FRAME_SIZE; ++i)
            {
                c.re[(size_t) i] = c.inBuf[(size_t) i] * window[(size_t) i];
                c.im[(size_t) i] = 0.0;
                energy += c.re[(size_t) i] * c.re[(size_t) i];
            }
            c.silent = energy / windowEnergy < silenceMeanSquare;
            fft.forward (c.re.data(), c.im.data());
            for (int b = 0; b < NUM_BINS; ++b)
                c.power[(size_t) b] = c.re[(size_t) b] * c.re[(size_t) b] + c.im[(size_t) b] * c.im[(size_t) b];
        }

        updateAutoNoise();
        updateLearning();

        // Choose the noise estimate for this frame. A channel without one (Auto, nothing
        // but silence heard yet) is left out of the linked gain below.
        const double* noise[MAX_CHANNELS] = {};
        bool haveNoise = false;
        std::unique_lock<std::mutex> profileLock (profileMutex, std::try_to_lock);
        if (params.useLearned && profileLock.owns_lock() && learnedReady.load())
        {
            for (int ch = 0; ch < nch; ++ch)
                noise[ch] = learnedProfile[(size_t) ch].data();
            haveNoise = true;
        }
        else
        {
            for (int ch = 0; ch < nch; ++ch)
                if (channels[(size_t) ch].started)
                {
                    noise[ch] = channels[(size_t) ch].cappedNoise.data();
                    haveNoise = true;
                }
        }

        const double smooth = std::clamp (params.smoothing, 0.0, 100.0) / 100.0;
        const double ddAlpha = 0.90 + 0.08 * smooth;  // decision-directed weight
        const double release = 0.85 * smooth;         // per-frame close-down smoothing
        const int freqRadius = (int) std::lround (3.0 * smooth);
        const double thresholdPow = std::pow (10.0, params.thresholdDb / 10.0);

        if (haveNoise)
        {
            // Wiener gain per bin, linked across channels (the most open channel wins).
            int used = 0;
            for (int ch = 0; ch < nch; ++ch)
                if (noise[ch] != nullptr)
                    ++used;
            for (int b = 0; b < NUM_BINS; ++b)
            {
                double g = 0.0, clean = 0.0, noisePower = 0.0;
                for (int ch = 0; ch < nch; ++ch)
                {
                    if (noise[ch] == nullptr)
                        continue;
                    auto& c = channels[(size_t) ch];
                    const double n = std::max (noise[ch][b] * thresholdPow, 1e-20);
                    const double post = c.power[(size_t) b] / n;
                    const double prior = ddAlpha * c.prevCleanPower[(size_t) b] / n + (1.0 - ddAlpha) * std::max (post - 1.0, 0.0);
                    g = std::max (g, prior / (1.0 + prior));
                    clean += prior * n; // decision-directed music power: steady, unlike |X|^2 - N
                    noisePower += n;
                }
                rawGain[(size_t) b] = g;
                cleanEstimate[(size_t) b] = clean / used;
                meanNoise[(size_t) b] = noisePower / used;
            }

            if (tuning.masking)
                applyMasking();

            // Smooth across neighbouring bins.
            for (int b = 0; b < NUM_BINS; ++b)
            {
                const int lo = std::max (0, b - freqRadius), hi = std::min (NUM_BINS - 1, b + freqRadius);
                double sum = 0.0;
                for (int k = lo; k <= hi; ++k)
                    sum += rawGain[(size_t) k];
                const double g = sum / (hi - lo + 1);
                // Open immediately (keeps transients), close down smoothly (less musical noise).
                double& sg = smoothedGain[(size_t) b];
                sg = g >= sg ? g : sg * release + g * (1.0 - release);
            }

            // Per-band reduction depth.
            for (int b = 0; b < NUM_BINS; ++b)
            {
                const double pos = bandPos[(size_t) b];
                const int k = std::min ((int) pos, NUM_BANDS - 2);
                const double frac = pos - k;
                const double amount = params.bandAmount[(size_t) k] * (1.0 - frac) + params.bandAmount[(size_t) (k + 1)] * frac;
                const double depthDb = std::max (0.0, params.reductionDb) * std::clamp (amount, 0.0, 100.0) / 100.0;
                const double gMin = std::pow (10.0, -depthDb / 20.0);
                finalGain[(size_t) b] = gMin + (1.0 - gMin) * smoothedGain[(size_t) b];
            }
        }
        else
        {
            finalGain.fill (1.0);
            smoothedGain.fill (1.0);
        }

        publishAnalysis (haveNoise ? noise : nullptr, thresholdPow);
        profileLock = {};

        for (int ch = 0; ch < nch; ++ch)
        {
            auto& c = channels[(size_t) ch];
            for (int b = 0; b < NUM_BINS; ++b)
            {
                const double g = finalGain[(size_t) b];
                c.re[(size_t) b] *= g;
                c.im[(size_t) b] *= g;
                c.prevCleanPower[(size_t) b] = g * g * c.power[(size_t) b];
            }
            for (int b = NUM_BINS; b < FRAME_SIZE; ++b)
            {
                const int mirror = FRAME_SIZE - b;
                c.re[(size_t) b] = c.re[(size_t) mirror];
                c.im[(size_t) b] = -c.im[(size_t) mirror];
            }
            fft.inverse (c.re.data(), c.im.data());

            // Shift the output accumulator by one hop and overlap-add the new frame.
            std::move (c.outBuf.begin() + HOP_SIZE, c.outBuf.end(), c.outBuf.begin());
            std::fill (c.outBuf.end() - HOP_SIZE, c.outBuf.end(), 0.0f);
            constexpr double norm = 1.0 / 1.5;
            for (int i = 0; i < FRAME_SIZE; ++i)
                c.outBuf[(size_t) i] += (float) (c.re[(size_t) i] * window[(size_t) i] * norm);

            // The dry signal, delayed to line up with outBuf, for the noise-only listen mode.
            std::copy (c.inBuf.begin(), c.inBuf.begin() + HOP_SIZE, c.dryBuf.begin());
            std::move (c.inBuf.begin() + HOP_SIZE, c.inBuf.end(), c.inBuf.begin());
        }
    }

    /**
     * Raises each bin's gain to the point where the noise left in it would sit under
     * the masking threshold of the music around it: noise the music already hides is
     * left alone, so the music in those bins is not touched either.
     */
    void applyMasking()
    {
        // Music energy per critical band, from the per-bin estimate made with the gains.
        std::array<double, NUM_BARK_BANDS> bandEnergy {};
        for (int b = 0; b < NUM_BINS; ++b)
            bandEnergy[(size_t) barkOf[(size_t) b]] += cleanEstimate[(size_t) b];

        // Spread across critical bands, step down by the offset, share out per bin.
        const double offset = std::pow (10.0, -tuning.maskOffsetDb / 10.0);
        std::array<double, NUM_BARK_BANDS> bandThreshold {};
        for (int i = 0; i < NUM_BARK_BANDS; ++i)
        {
            double sum = 0.0;
            for (int j = 0; j < NUM_BARK_BANDS; ++j)
                sum += bandEnergy[(size_t) j] * spreading[(size_t) i][(size_t) j];
            bandThreshold[(size_t) i] = sum * offset / std::max (1, barkBins[(size_t) i]);
        }

        for (int b = 0; b < NUM_BINS; ++b)
        {
            const double t = bandThreshold[(size_t) barkOf[(size_t) b]];
            // Short forward masking: the threshold decays rather than drops.
            double& m = maskThreshold[(size_t) b];
            m = std::max (t, m * 0.5);
            const double g = std::sqrt (m / std::max (meanNoise[(size_t) b], 1e-20));
            rawGain[(size_t) b] = std::max (rawGain[(size_t) b], std::min (1.0, g));
        }
    }

    /**
     * Minimum statistics (Martin 2001, simplified): track each bin's minimum smoothed
     * power over NUM_SUBWINDOWS sub-windows, compensate the minimum's bias, then
     * median-smooth across frequency so music peaks do not leak into the estimate.
     */
    void updateAutoNoise()
    {
        const double a = tuning.psdSmoothing;
        const bool subwindowDone = ++subwindowCounter >= subWindowFrames;
        if (subwindowDone)
            subwindowCounter = 0;

        for (int ch = 0; ch < numChannels; ++ch)
        {
            auto& c = channels[(size_t) ch];
            // A frame straddling the start of the audio is partly silence, which would
            // drag the minimum (and so the estimate) far below the real noise.
            c.framesSinceSilence = c.silent ? 0 : c.framesSinceSilence + 1;
            if (c.framesSinceSilence < FRAME_SIZE / HOP_SIZE)
                continue;

            if (! c.started)
            {
                // First audio: start the estimate from this frame so denoising begins at once.
                // A single periodogram is far too noisy to take minima of, so start from a
                // local average across neighbouring bins.
                for (int b = 0; b < NUM_BINS; ++b)
                {
                    const int lo = std::max (0, b - 4), hi = std::min (NUM_BINS - 1, b + 4);
                    double sum = 0.0;
                    for (int k = lo; k <= hi; ++k)
                        sum += c.power[(size_t) k];
                    c.smoothedPower[(size_t) b] = sum / (hi - lo + 1);
                }
                for (auto& m : c.subwindowMin)
                    m.fill (HUGE_VAL);
                c.currentMin = c.smoothedPower;
                c.started = true;
            }

            for (int b = 0; b < NUM_BINS; ++b)
            {
                double& s = c.smoothedPower[(size_t) b];
                s = a * s + (1.0 - a) * c.power[(size_t) b];
                c.currentMin[(size_t) b] = std::min (c.currentMin[(size_t) b], s);

                double m = c.currentMin[(size_t) b];
                for (const auto& sub : c.subwindowMin)
                    m = std::min (m, sub[(size_t) b]);
                c.rawNoise[(size_t) b] = m * minBias;
            }

            if (subwindowDone)
            {
                c.subwindowMin[(size_t) c.subwindowWrite] = c.currentMin;
                c.subwindowWrite = (c.subwindowWrite + 1) % NUM_SUBWINDOWS;
                c.currentMin.fill (HUGE_VAL);
                for (int b = 0; b < NUM_BINS; ++b)
                    c.currentMin[(size_t) b] = c.smoothedPower[(size_t) b];
            }
        }

        // Across-frequency median, a quarter of the bins per frame (all of them while starting).
        const int binsPerSlice = (NUM_BINS + MEDIAN_SLICES - 1) / MEDIAN_SLICES;
        for (int ch = 0; ch < numChannels; ++ch)
        {
            auto& c = channels[(size_t) ch];
            if (! c.started || c.framesSinceSilence < FRAME_SIZE / HOP_SIZE)
                continue;
            const bool all = ! c.medianReady;
            const int first = all ? 0 : medianSlice * binsPerSlice;
            const int last = all ? NUM_BINS : std::min (NUM_BINS, first + binsPerSlice);
            for (int b = first; b < last; ++b)
            {
                if (tuning.noiseMedianOctaves <= 0.0 || b == 0)
                {
                    c.autoNoise[(size_t) b] = c.rawNoise[(size_t) b];
                    continue;
                }
                const int lo = medianLo[(size_t) b], hi = medianHi[(size_t) b];
                const int count = hi - lo + 1;
                std::copy (c.rawNoise.begin() + lo, c.rawNoise.begin() + hi + 1, medianScratch.begin());
                const int k = std::clamp ((int) std::lround (tuning.noiseFreqPercentile / 100.0 * (count - 1)), 0, count - 1);
                std::nth_element (medianScratch.begin(), medianScratch.begin() + k, medianScratch.begin() + count);
                // Never raises a bin above its own minimum-statistics value.
                c.autoNoise[(size_t) b] = std::min (c.rawNoise[(size_t) b], medianScratch[(size_t) k]);
            }
            c.medianReady = true;

            if (tuning.maxTiltDbPerOctave >= 0.0 && refHi > refLo)
            {
                const int count = refHi - refLo + 1;
                std::copy (c.autoNoise.begin() + refLo, c.autoNoise.begin() + refHi + 1, medianScratch.begin());
                std::nth_element (medianScratch.begin(), medianScratch.begin() + count / 2, medianScratch.begin() + count);
                const double reference = medianScratch[(size_t) (count / 2)];
                for (int b = 1; b < refLo; ++b)
                    c.cappedNoise[(size_t) b] = std::min (c.autoNoise[(size_t) b], reference * tiltCap[(size_t) b]);
                std::copy (c.autoNoise.begin() + refLo, c.autoNoise.end(), c.cappedNoise.begin() + refLo);
                c.cappedNoise[0] = c.cappedNoise[1];
            }
            else
            {
                c.cappedNoise = c.autoNoise;
            }
        }
        medianSlice = (medianSlice + 1) % MEDIAN_SLICES;
    }

    /** While learning, averages each bin's power; the profile is committed when learning stops. */
    void updateLearning()
    {
        if (params.learning)
        {
            if (! wasLearning)
            {
                for (auto& c : channels)
                    c.learnSum.fill (0.0);
                learnFrames = 0;
            }
            for (int ch = 0; ch < numChannels; ++ch)
                for (int b = 0; b < NUM_BINS; ++b)
                    channels[(size_t) ch].learnSum[(size_t) b] += channels[(size_t) ch].power[(size_t) b];
            ++learnFrames;
        }
        else if (wasLearning && learnFrames >= minLearnFrames)
        {
            std::unique_lock<std::mutex> lock (profileMutex, std::try_to_lock);
            if (! lock.owns_lock())
                return; // try again next frame; wasLearning stays set
            for (int ch = 0; ch < MAX_CHANNELS; ++ch)
            {
                const auto& src = channels[(size_t) std::min (ch, numChannels - 1)].learnSum;
                for (int b = 0; b < NUM_BINS; ++b)
                    learnedProfile[(size_t) ch][(size_t) b] = src[(size_t) b] / learnFrames;
            }
            learnedReady = true;
        }
        wasLearning = params.learning;
    }

    void publishAnalysis (const double* const* noise, double thresholdPow)
    {
        std::unique_lock<std::mutex> lock (analysisMutex, std::try_to_lock);
        if (! lock.owns_lock())
            return;
        const double scale = 1.0 / numChannels;
        for (int b = 0; b < NUM_BINS; ++b)
        {
            double in = 0.0, thr = 0.0;
            for (int ch = 0; ch < numChannels; ++ch)
            {
                in += channels[(size_t) ch].power[(size_t) b];
                if (noise != nullptr && noise[ch] != nullptr)
                    thr += noise[ch][b];
            }
            const double g = finalGain[(size_t) b];
            analysis.input[(size_t) b] = (float) (in * scale);
            analysis.output[(size_t) b] = (float) (in * scale * g * g);
            analysis.threshold[(size_t) b] = (float) (thr * scale * thresholdPow);
        }
        analysis.hasThreshold = noise != nullptr;
    }

    static constexpr int MEDIAN_SLICES = 4;

    FFT fft;
    Params params;
    double sampleRate = 48000.0;
    int numChannels = 2;
    std::vector<double> window;
    std::array<Channel, MAX_CHANNELS> channels;
    std::array<double, NUM_BINS> bandPos {}, rawGain {}, smoothedGain {}, finalGain {}, maskThreshold {}, meanNoise {}, cleanEstimate {};
    std::array<int, NUM_BINS> barkOf {}, medianLo {}, medianHi {};
    std::array<int, NUM_BARK_BANDS> barkBins {};
    std::array<std::array<double, NUM_BARK_BANDS>, NUM_BARK_BANDS> spreading {};
    std::array<double, NUM_BINS> medianScratch {}, tiltCap {};
    int refLo = 1, refHi = 1;
    double minBias = 3.37;
    int hopCount = 0, subWindowFrames = 1, subwindowCounter = 0, medianSlice = 0, minLearnFrames = 4;
    double windowEnergy = FRAME_SIZE * 0.375; // sum of the squared Hann window
    const double silenceMeanSquare = std::pow (10.0, SILENCE_RMS_DB / 10.0);

    int learnFrames = 0;
    bool wasLearning = false;
    mutable std::mutex profileMutex;
    std::array<std::array<double, NUM_BINS>, MAX_CHANNELS> learnedProfile {};
    std::atomic<bool> learnedReady { false };

    std::mutex analysisMutex;
    Analysis analysis;
};

} // namespace mcd
