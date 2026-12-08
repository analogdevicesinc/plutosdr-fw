#include "gps_l1ca_acquisition.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <iostream>

namespace gps {

using namespace std;

namespace {

constexpr array<unsigned, 32> kPrnG2Delays = {
    5,   6,   7,   8,   17,  18,  139, 140, 141, 251, 252,
    254, 255, 256, 257, 258, 469, 470, 471, 472, 473, 474,
    509, 512, 513, 514, 515, 516, 859, 860, 861, 862};

using Complex = complex<float>;

array<int8_t, kGpsL1CaCodeLengthChips> makeCaCode(unsigned prn) {
  if (prn < 1 || prn > kPrnG2Delays.size()) {
    throw invalid_argument("GPS L1 C/A PRN must be in the range 1 through 32");
  }

  array<bool, 10> g1;
  array<bool, 10> g2;
  g1.fill(true);
  g2.fill(true);
  array<bool, kGpsL1CaCodeLengthChips> g1Sequence{};
  array<bool, kGpsL1CaCodeLengthChips> g2Sequence{};

  // Generate one period of each all-ones-initialized register.
  for (size_t chip = 0; chip < kGpsL1CaCodeLengthChips; ++chip) {
    g1Sequence[chip] = g1[0];
    g2Sequence[chip] = g2[0];
    const bool g1Feedback = g1[7] ^ g1[0];
    const bool g2Feedback = g2[8] ^ g2[7] ^ g2[4] ^ g2[2] ^ g2[1] ^ g2[0];
    for (size_t stage = 0; stage < 9; ++stage) {
      g1[stage] = g1[stage + 1];
      g2[stage] = g2[stage + 1];
    }
    g1[9] = g1Feedback;
    g2[9] = g2Feedback;
  }

  // Apply the PRN's G2 phase assignment, then map binary chips to +/-1.
  array<int8_t, kGpsL1CaCodeLengthChips> code{};
  const size_t initialG2Index =
      (kGpsL1CaCodeLengthChips - kPrnG2Delays[prn - 1]) %
      kGpsL1CaCodeLengthChips;
  for (size_t chip = 0; chip < kGpsL1CaCodeLengthChips; ++chip) {
    const bool binaryChip =
        g1Sequence[chip] ^
        g2Sequence[(initialG2Index + chip) % kGpsL1CaCodeLengthChips];
    code[chip] = binaryChip ? 1 : -1;
  }
  return code;
}

void fft(vector<Complex> &values, bool inverse) {
  // Iterative radix-2 FFT; the inverse transform includes 1/N normalization.
  const size_t size = values.size();
  for (size_t i = 1, reversed = 0; i < size; ++i) {
    size_t bit = size >> 1;
    for (; reversed & bit; bit >>= 1) {
      reversed ^= bit;
    }
    reversed ^= bit;
    if (i < reversed) {
      swap(values[i], values[reversed]);
    }
  }

  for (size_t length = 2; length <= size;) {
    const float angle =
        static_cast<float>((inverse ? 2.0 : -2.0) * M_PI / length);
    const Complex root(cos(angle), sin(angle));
    for (size_t start = 0; start < size; start += length) {
      Complex rotation(1.0F, 0.0F);
      for (size_t offset = 0; offset < length / 2; ++offset) {
        const Complex even = values[start + offset];
        const Complex odd = values[start + offset + length / 2] * rotation;
        values[start + offset] = even + odd;
        values[start + offset + length / 2] = even - odd;
        rotation *= root;
      }
    }
    if (length == size) {
      break;
    }
    length *= 2;
  }

  if (inverse) {
    const float scale = 1.0F / static_cast<float>(size);
    for (Complex &value : values) {
      value *= scale;
    }
  }
}

size_t nextPowerOfTwo(size_t required) {
  size_t size = 1;
  while (size < required) {
    if (size > numeric_limits<size_t>::max() / 2) {
      throw length_error("Acquisition FFT size is too large");
    }
    size *= 2;
  }
  return size;
}

using SpectrumKey = pair<unsigned, double>;
using Spectrum = vector<Complex>;

shared_ptr<const Spectrum> codeSpectrum(unsigned prn, double sampleRateHz,
                                        size_t samplesPerCode, size_t fftSize) {
  static mutex cacheMutex;
  static map<SpectrumKey, shared_ptr<const Spectrum>> cache;
  const SpectrumKey key(prn, sampleRateHz);
  lock_guard<mutex> lock(cacheMutex);
  const auto found = cache.find(key);
  if (found != cache.end()) {
    return found->second;
  }

  // Sample the periodic code at Fs and cache its spectrum for this search grid.
  const auto chips = makeCaCode(prn);
  Spectrum transformedCode(fftSize, Complex(0.0F, 0.0F));
  for (size_t sample = 0; sample < samplesPerCode; ++sample) {
    const auto chip = static_cast<size_t>(
        floor(static_cast<double>(sample) * kGpsL1CaChipRateHz / sampleRateHz));
    const size_t boundedChip = min(chip, kGpsL1CaCodeLengthChips - 1);
    transformedCode[sample] =
        Complex(static_cast<float>(chips[boundedChip]), 0.0F);
  }
  fft(transformedCode, false);
  shared_ptr<const Spectrum> result =
      make_shared<const Spectrum>(move(transformedCode));
  cache.emplace(key, result);
  return result;
}

vector<unsigned> requestedPrns(const AcquisitionConfig &config) {
  if (!config.prns.empty()) {
    return config.prns;
  }
  vector<unsigned> prns;
  prns.reserve(32);
  for (unsigned prn = 1; prn <= 32; ++prn) {
    prns.push_back(prn);
  }
  return prns;
}

double normalizePhase(double phase, size_t periodSamples) {
  phase = fmod(phase, static_cast<double>(periodSamples));
  return phase < 0.0 ? phase + periodSamples : phase;
}

} // namespace

array<int8_t, kGpsL1CaCodeLengthChips> generateGpsL1CaCode(unsigned prn) {
  return makeCaCode(prn);
}

vector<AcquisitionResult> acquireGpsL1Ca(const IqSample *samples,
                                         size_t sample_count,
                                         uint64_t first_sample_index,
                                         const AcquisitionConfig &config) {
  if (!isfinite(config.sample_rate_hz) || config.sample_rate_hz <= 0.0) {
    throw invalid_argument("sample_rate_hz must be finite and positive");
  }
  if (!isfinite(config.intermediate_frequency_hz) ||
      !isfinite(config.doppler_min_hz) || !isfinite(config.doppler_max_hz) ||
      !isfinite(config.doppler_step_hz) ||
      !isfinite(config.peak_ratio_threshold) || config.doppler_step_hz <= 0.0 ||
      config.doppler_min_hz > config.doppler_max_hz ||
      config.peak_ratio_threshold <= 0.0) {
    throw invalid_argument("Invalid GPS L1 C/A acquisition configuration");
  }
  if (samples == nullptr && sample_count != 0) {
    throw invalid_argument(
        "samples must not be null when sample_count is nonzero");
  }

  const vector<unsigned> prns = requestedPrns(config);
  for (const unsigned prn : prns) {
    if (prn < 1 || prn > 32) {
      throw invalid_argument(
          "GPS L1 C/A PRN must be in the range 1 through 32");
    }
  }

  const double exactSamplesPerCode =
      config.sample_rate_hz * kGpsL1CaCodePeriodSeconds;
  const double roundedSamplesPerCode = round(exactSamplesPerCode);
  if (roundedSamplesPerCode < 1.0 ||
      abs(exactSamplesPerCode - roundedSamplesPerCode) > 1e-9) {
    throw invalid_argument("sample_rate_hz must produce an integer number of "
                           "samples per millisecond");
  }
  if (exactSamplesPerCode >
      static_cast<double>(numeric_limits<size_t>::max() / 2)) {
    throw length_error("GPS L1 C/A code period is too large for this platform");
  }
  const size_t samplesPerCode = static_cast<size_t>(roundedSamplesPerCode);
  const size_t fftSize = nextPowerOfTwo(samplesPerCode * 2 - 1);
  // Build an inclusive Doppler grid and reject carrier hypotheses outside
  // Nyquist.
  const double binsExact =
      (config.doppler_max_hz - config.doppler_min_hz) / config.doppler_step_hz;
  if (binsExact > 1000000.0) {
    throw invalid_argument("Doppler grid contains too many frequency bins");
  }
  const size_t binCount = static_cast<size_t>(floor(binsExact + 1e-10)) + 1;
  const double nyquistHz = config.sample_rate_hz / 2.0;
  for (size_t bin = 0; bin < binCount; ++bin) {
    const double frequencyHz =
        config.intermediate_frequency_hz + config.doppler_min_hz +
        static_cast<double>(bin) * config.doppler_step_hz;
    if (abs(frequencyHz) >= nyquistHz) {
      throw invalid_argument(
          "IF plus Doppler search grid must be inside the Nyquist interval");
    }
  }

  vector<AcquisitionResult> results(prns.size());
  for (size_t index = 0; index < prns.size(); ++index) {
    results[index].prn = prns[index];
    results[index].input_sample_index = first_sample_index;
    results[index].peak_ratio_threshold = config.peak_ratio_threshold;
  }
  if (sample_count < samplesPerCode * 2) {
    return results;
  }

  // Search each PRN over Doppler; within each bin, keep the stronger
  // independent dwell.
  vector<Complex> wipedPeriod(samplesPerCode);
  vector<Complex> transformedInput(fftSize);
  const double phaseStep = -2.0 * M_PI / config.sample_rate_hz;
  const size_t samplesPerChip =
      static_cast<size_t>(ceil(config.sample_rate_hz / kGpsL1CaChipRateHz));

  for (size_t resultIndex = 0; resultIndex < prns.size(); ++resultIndex) {
    const unsigned prn = prns[resultIndex];
    const auto localCodeSpectrum =
        codeSpectrum(prn, config.sample_rate_hz, samplesPerCode, fftSize);
    double bestPower = -1.0;
    size_t bestPhase = 0;
    vector<double> currentPower(samplesPerCode, 0.0);
    vector<double> winningPower(samplesPerCode, 0.0);

    for (size_t bin = 0; bin < binCount; ++bin) {
      const double dopplerHz =
          config.doppler_min_hz +
          static_cast<double>(bin) * config.doppler_step_hz;
      const double carrierHz = config.intermediate_frequency_hz + dopplerHz;
      const double rotationAngle = phaseStep * carrierHz;
      const Complex rotationStep(static_cast<float>(cos(rotationAngle)),
                                 static_cast<float>(sin(rotationAngle)));
      for (size_t dwell = 0; dwell < 2; ++dwell) {
        Complex rotation(1.0F, 0.0F);
        for (size_t sample = 0; sample < samplesPerCode; ++sample) {
          const IqSample &iq = samples[dwell * samplesPerCode + sample];
          const Complex input(static_cast<float>(iq.i),
                              static_cast<float>(iq.q));
          wipedPeriod[sample] = input * rotation;
          rotation *= rotationStep;
        }

        fill(transformedInput.begin(), transformedInput.end(),
             Complex(0.0F, 0.0F));
        copy(wipedPeriod.begin(), wipedPeriod.end(), transformedInput.begin());
        // Zero padding avoids circular aliasing; combine both lag ranges below.
        fft(transformedInput, false);
        for (size_t fftIndex = 0; fftIndex < fftSize; ++fftIndex) {
          transformedInput[fftIndex] *= conj((*localCodeSpectrum)[fftIndex]);
        }
        fft(transformedInput, true);

        for (size_t phase = 0; phase < samplesPerCode; ++phase) {
          Complex correlation = transformedInput[phase];
          if (phase != 0) {
            correlation += transformedInput[fftSize - samplesPerCode + phase];
          }
          const double real = static_cast<double>(correlation.real());
          const double imag = static_cast<double>(correlation.imag());
          const double power = real * real + imag * imag;
          if (!isfinite(power)) {
            throw runtime_error("Non-finite GPS acquisition correlation power");
          }
          currentPower[phase] = max(currentPower[phase], power);
        }
      }

      double binMaximum = -1.0;
      size_t binPhase = 0;
      for (size_t phase = 0; phase < samplesPerCode; ++phase) {
        if (currentPower[phase] > binMaximum) {
          binMaximum = currentPower[phase];
          binPhase = phase;
        }
      }
      if (binMaximum > bestPower) {
        bestPower = binMaximum;
        bestPhase = binPhase;
        results[resultIndex].peak_power = binMaximum;
        results[resultIndex].doppler_hz = dopplerHz;
        winningPower = currentPower;
      }
      fill(currentPower.begin(), currentPower.end(), 0.0);
    }

    // Compare against the strongest same-row peak outside a one-chip guard.
    const double peak = winningPower[bestPhase];
    double secondPeak = 0.0;
    for (size_t phase = 0; phase < samplesPerCode; ++phase) {
      const size_t directDistance =
          phase > bestPhase ? phase - bestPhase : bestPhase - phase;
      const size_t circularDistance =
          min(directDistance, samplesPerCode - directDistance);
      if (circularDistance > samplesPerChip) {
        secondPeak = max(secondPeak, winningPower[phase]);
      }
    }

    // Parabolic interpolation refines phase by at most half a sample.
    double fractionalOffset = 0.0;
    const double left =
        winningPower[(bestPhase + samplesPerCode - 1) % samplesPerCode];
    const double center = winningPower[bestPhase];
    const double right = winningPower[(bestPhase + 1) % samplesPerCode];
    const double curvature = left - 2.0 * center + right;
    if (curvature < 0.0) {
      fractionalOffset = clamp(0.5 * (left - right) / curvature, -0.5, 0.5);
    }

    const double phaseSamplesInWindow = normalizePhase(
        static_cast<double>(bestPhase) + fractionalOffset, samplesPerCode);
    const double phaseSeconds =
        fmod(phaseSamplesInWindow / config.sample_rate_hz,
             kGpsL1CaCodePeriodSeconds);
    const double phaseSamples = phaseSeconds * config.sample_rate_hz;
    results[resultIndex].code_phase_samples = phaseSamples;
    results[resultIndex].code_phase_seconds = phaseSeconds;
    results[resultIndex].code_phase_chips =
        fmod(phaseSeconds * kGpsL1CaChipRateHz,
             static_cast<double>(kGpsL1CaCodeLengthChips));
    results[resultIndex].second_peak_power = secondPeak;
    const double ratioFloor =
        numeric_limits<double>::epsilon() * max(peak, 1.0);
    results[resultIndex].peak_ratio =
        secondPeak > ratioFloor
            ? peak / secondPeak
            : (peak > ratioFloor ? numeric_limits<double>::max() : 0.0);
    if (!isfinite(results[resultIndex].peak_ratio)) {
      throw runtime_error("Non-finite GPS acquisition peak ratio");
    }
    results[resultIndex].detected =
        results[resultIndex].peak_ratio > config.peak_ratio_threshold;

    // Temporary local diagnostic; uncomment to inspect each searched PRN.
    // cout << "Acq PRN " << results[resultIndex].prn << ": "
    //      << (results[resultIndex].detected ? "acquired" : "not acquired")
    //      << ", Doppler=" << results[resultIndex].doppler_hz << " Hz"
    //      << ", code phase=" << results[resultIndex].code_phase_samples
    //      << " samples, peak=" << results[resultIndex].peak_power
    //      << ", second=" << results[resultIndex].second_peak_power
    //      << ", ratio=" << results[resultIndex].peak_ratio << "/"
    //      << results[resultIndex].peak_ratio_threshold << '\n';
  }

  return results;
}

} // namespace gps
