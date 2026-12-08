#ifndef GPS_L1CA_ACQUISITION_HPP
#define GPS_L1CA_ACQUISITION_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gps {
using namespace std;

struct IqSample {
	int16_t i;
	int16_t q;
};

constexpr size_t kGpsL1CaCodeLengthChips = 1023;
constexpr double kGpsL1CaChipRateHz = 1023000.0;
constexpr double kGpsL1CaCodePeriodSeconds = 0.001;

// Returns one chip per element, with binary 1 mapped to +1 and binary 0 to -1.
array<int8_t, kGpsL1CaCodeLengthChips> generateGpsL1CaCode(unsigned prn);

struct AcquisitionConfig {
	// Complex baseband sample rate in samples per second.
	double sample_rate_hz = 0.0;
	// Nominal digital IF in hertz; searched frequencies are IF plus Doppler.
	double intermediate_frequency_hz = 0.0;
	// Empty is replaced with PRNs 1 through 32.
	vector<unsigned> prns {
		1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
		17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};
	// Inclusive signed residual Doppler search limits, in hertz.
	double doppler_min_hz = -5000.0;
	double doppler_max_hz = 5000.0;
	// Doppler grid spacing in hertz.
	double doppler_step_hz = 500.0;
	// Minimum peak-to-secondary-peak power ratio for detection.
	double peak_ratio_threshold = 2.5;
};

struct AcquisitionResult {
	unsigned prn = 0;
	bool detected = false;
	// Signed residual Doppler estimate relative to intermediate_frequency_hz.
	double doppler_hz = 0.0;
	// Winning code alignment, modulo one code period, in samples.
	double code_phase_samples = 0.0;
	// Winning code alignment, modulo one code period, in seconds.
	double code_phase_seconds = 0.0;
	// Winning code alignment, modulo 1023 chips.
	double code_phase_chips = 0.0;
	// Squared correlation magnitude of the winning peak.
	double peak_power = 0.0;
	// Largest squared correlation magnitude more than one chip from the winner.
	double second_peak_power = 0.0;
	// peak_power / second_peak_power, or zero when both are zero.
	double peak_ratio = 0.0;
	// Configured detection threshold used to compute detected.
	double peak_ratio_threshold = 2.5;
	// Absolute sample index at the beginning of the supplied block.
	uint64_t input_sample_index = 0;
};

// Uses the first two complete 1 ms code periods. Each dwell is correlated
// independently and the stronger power is retained per Doppler/code-phase
// cell. Correlation is R[k] = sum_n x[n] * conj(code[(n-k) mod N]); therefore
// x[n] = code[(n-k) mod N] reports positive code phase k. Signed I/Q fields
// are explicitly converted to complex baseband samples. A block shorter than
// two code periods returns one undetected result per PRN. Invalid configuration
// or PRNs throw invalid_argument.
vector<AcquisitionResult> acquireGpsL1Ca(
	const IqSample *samples,
	size_t sample_count,
	uint64_t first_sample_index,
	const AcquisitionConfig &config);

} // namespace gps

#endif