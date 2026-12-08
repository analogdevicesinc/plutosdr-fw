#include "gps_l1ca_acquisition.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace std;

namespace {

struct SyntheticSatellite {
	unsigned prn;
	double dopplerHz;
	size_t delaySamples;
	double amplitude;
};

string codeBits(const array<int8_t, gps::kGpsL1CaCodeLengthChips> &code,
		size_t count)
{
	string result;
	for (size_t index = 0; index < count; ++index)
		result += code[index] > 0 ? '1' : '0';
	return result;
}

vector<gps::IqSample> makeSignal(double sampleRateHz,
		const vector<SyntheticSatellite> &satellites,
		double noiseSigma = 0.0, uint32_t seed = 1,
		bool invertSecondDwell = false, double intermediateFrequencyHz = 0.0)
{
	const size_t samplesPerCode = static_cast<size_t>(
		round(sampleRateHz * gps::kGpsL1CaCodePeriodSeconds));
	vector<array<int8_t, gps::kGpsL1CaCodeLengthChips>> codes;
	for (const SyntheticSatellite &satellite : satellites)
		codes.push_back(gps::generateGpsL1CaCode(satellite.prn));

	mt19937 random(seed);
	normal_distribution<double> noise(0.0, max(noiseSigma, 1e-12));
	vector<gps::IqSample> samples(2 * samplesPerCode);
	for (size_t sample = 0; sample < samples.size(); ++sample) {
		double real = noiseSigma > 0.0 ? noise(random) : 0.0;
		double imag = noiseSigma > 0.0 ? noise(random) : 0.0;
		const size_t dwell = sample / samplesPerCode;
		for (size_t sat = 0; sat < satellites.size(); ++sat) {
			const SyntheticSatellite &satellite = satellites[sat];
			const size_t sampleInPeriod = (sample % samplesPerCode + samplesPerCode -
				satellite.delaySamples % samplesPerCode) % samplesPerCode;
			const size_t codeIndex = static_cast<size_t>(floor(
				static_cast<double>(sampleInPeriod) * gps::kGpsL1CaChipRateHz / sampleRateHz));
			const double navBit = invertSecondDwell && dwell == 1 ? -1.0 : 1.0;
			const double carrierPhase = 2.0 * 3.14159265358979323846 *
				(intermediateFrequencyHz + satellite.dopplerHz) * sample / sampleRateHz;
			const double signal = satellite.amplitude * navBit * codes[sat][codeIndex];
			real += signal * cos(carrierPhase);
			imag += signal * sin(carrierPhase);
		}
		samples[sample].i = static_cast<int16_t>(clamp(lround(real), -32768L, 32767L));
		samples[sample].q = static_cast<int16_t>(clamp(lround(imag), -32768L, 32767L));
	}
	return samples;
}

gps::AcquisitionConfig configFor(double sampleRateHz, vector<unsigned> prns)
{
	gps::AcquisitionConfig config;
	config.sample_rate_hz = sampleRateHz;
	config.prns = move(prns);
	return config;
}

void assertAcquired(const gps::AcquisitionResult &result, double dopplerHz,
		size_t delaySamples, double maxPhaseErrorSamples = 0.2)
{
	assert(result.detected);
	assert(abs(result.doppler_hz - dopplerHz) < 251.0);
	assert(abs(result.code_phase_samples - delaySamples) < maxPhaseErrorSamples);
	assert(result.code_phase_seconds >= 0.0 && result.code_phase_seconds < 0.001);
	assert(result.code_phase_chips >= 0.0 && result.code_phase_chips < 1023.0);
	assert(isfinite(result.peak_power));
	assert(isfinite(result.second_peak_power));
	assert(isfinite(result.peak_ratio));
	assert(result.peak_ratio > result.peak_ratio_threshold);
}

template <typename Function>
void assertInvalidArgument(Function function)
{
	bool threw = false;
	try {
		function();
	} catch (const invalid_argument &) {
		threw = true;
	}
	assert(threw);
}

void testReferenceCodes()
{
	const auto prn1 = gps::generateGpsL1CaCode(1);
	const auto prn2 = gps::generateGpsL1CaCode(2);
	assert(prn1.size() == gps::kGpsL1CaCodeLengthChips);
	assert(all_of(prn1.begin(), prn1.end(), [](int8_t chip) {
		return chip == -1 || chip == 1;
	}));
	// Reference prefixes cross-checked against GNSS-SDR's GPS L1 C/A generator.
	assert(codeBits(prn1, 32) == "11001000001110010100100111100101");
	assert(codeBits(prn2, 32) == "11100100001110000011111010011001");
	assert(prn1 != prn2);
	assertInvalidArgument([] { gps::generateGpsL1CaCode(0); });
	assertInvalidArgument([] { gps::generateGpsL1CaCode(33); });
}

void testPositiveAndNegativeDoppler()
{
	constexpr double sampleRateHz = 2048000.0;
	constexpr double intermediateFrequencyHz = 20000.0;
	constexpr size_t delaySamples = 271;
	for (const double dopplerHz : {3000.0, -2500.0}) {
		const auto samples = makeSignal(sampleRateHz,
			{{1, dopplerHz, delaySamples, 7000.0}}, 0.0, 7, false,
			intermediateFrequencyHz);
		auto config = configFor(sampleRateHz, {1});
		config.intermediate_frequency_hz = intermediateFrequencyHz;
		const auto result = gps::acquireGpsL1Ca(samples.data(), samples.size(), 9000, config).front();
		assert(result.prn == 1 && result.input_sample_index == 9000);
		assert(result.doppler_hz == dopplerHz);
		assertAcquired(result, dopplerHz, delaySamples);
	}
}

void testOffGridDopplerAndWraparound()
{
	constexpr double sampleRateHz = 1023000.0;
	constexpr size_t delaySamples = 1018;
	const auto samples = makeSignal(sampleRateHz,
		{{2, 1720.0, delaySamples, 7000.0}});
	auto config = configFor(sampleRateHz, {2});
	const auto result = gps::acquireGpsL1Ca(samples.data(), samples.size(), 0, config).front();
	assertAcquired(result, 1720.0, delaySamples);
	assert(result.doppler_hz == 1500.0 || result.doppler_hz == 2000.0);
}

void testNoiseAndNoSignal()
{
	constexpr double sampleRateHz = 1023000.0;
	for (const double noiseSigma : {1000.0, 2500.0}) {
		const auto samples = makeSignal(sampleRateHz,
			{{3, -1000.0, 444, 6500.0}}, noiseSigma, 12345);
		auto config = configFor(sampleRateHz, {3});
		const auto result = gps::acquireGpsL1Ca(samples.data(), samples.size(), 0, config).front();
		assertAcquired(result, -1000.0, 444, 0.3);
	}

	auto config = configFor(sampleRateHz, {4});
	config.doppler_min_hz = -1000.0;
	config.doppler_max_hz = 1000.0;
	config.doppler_step_hz = 500.0;
	unsigned falseDetections = 0;
	for (uint32_t seed = 1; seed <= 8; ++seed) {
		const auto noiseOnly = makeSignal(sampleRateHz, {}, 5000.0, seed);
		const auto result = gps::acquireGpsL1Ca(noiseOnly.data(), noiseOnly.size(), 0, config).front();
		falseDetections += result.detected ? 1U : 0U;
		assert(isfinite(result.peak_ratio));
	}
	assert(falseDetections <= 1);

	vector<gps::IqSample> zeros(2 * 1023, gps::IqSample{0, 0});
	const auto zeroResult = gps::acquireGpsL1Ca(zeros.data(), zeros.size(), 0, config).front();
	assert(!zeroResult.detected && zeroResult.peak_ratio == 0.0);
}

void testMultipleSatellitesAndNavigationBitTransition()
{
	constexpr double sampleRateHz = 1023000.0;
	const vector<SyntheticSatellite> satellites = {
		{5, -1500.0, 183, 6500.0},
		{12, 2500.0, 721, 6500.0}};
	auto config = configFor(sampleRateHz, {5, 12});
	const auto mixed = makeSignal(sampleRateHz, satellites, 100.0, 88);
	const auto results = gps::acquireGpsL1Ca(mixed.data(), mixed.size(), 50, config);
	assert(results.size() == 2);
	assertAcquired(results[0], -1500.0, 183);
	assertAcquired(results[1], 2500.0, 721);

	const auto transitioned = makeSignal(sampleRateHz,
		{{7, 1000.0, 309, 7000.0}}, 0.0, 91, true);
	auto transitionConfig = configFor(sampleRateHz, {7});
	const auto transitionResult = gps::acquireGpsL1Ca(
		transitioned.data(), transitioned.size(), 0, transitionConfig).front();
	assertAcquired(transitionResult, 1000.0, 309);
}

void testValidationAndShortBlocks()
{
	auto config = configFor(1023000.0, {1, 2});
	vector<gps::IqSample> shortBlock(2045, gps::IqSample{0, 0});
	const auto shortResults = gps::acquireGpsL1Ca(
		shortBlock.data(), shortBlock.size(), 42, config);
	assert(shortResults.size() == 2);
	assert(shortResults[0].prn == 1 && !shortResults[0].detected);
	assert(shortResults[1].prn == 2 && !shortResults[1].detected);
	assert(shortResults[0].input_sample_index == 42);
	assert(shortResults[0].peak_ratio_threshold == 2.5);

	gps::AcquisitionConfig defaults;
	defaults.sample_rate_hz = 1023000.0;
	const auto defaultResults = gps::acquireGpsL1Ca(nullptr, 0, 0, defaults);
	assert(defaultResults.size() == 32);
	assert(defaultResults.front().prn == 1 && defaultResults.back().prn == 32);

	config.sample_rate_hz = 1023500.0;
	assertInvalidArgument([&] {
		gps::acquireGpsL1Ca(shortBlock.data(), shortBlock.size(), 0, config);
	});
	config = configFor(1023000.0, {33});
	assertInvalidArgument([&] {
		gps::acquireGpsL1Ca(shortBlock.data(), shortBlock.size(), 0, config);
	});
	config = configFor(1023000.0, {1});
	config.doppler_step_hz = 0.0;
	assertInvalidArgument([&] {
		gps::acquireGpsL1Ca(shortBlock.data(), shortBlock.size(), 0, config);
	});
	config.doppler_step_hz = 500.0;
	config.doppler_min_hz = 1000.0;
	config.doppler_max_hz = -1000.0;
	assertInvalidArgument([&] {
		gps::acquireGpsL1Ca(shortBlock.data(), shortBlock.size(), 0, config);
	});
	config.doppler_min_hz = -1000.0;
	config.doppler_max_hz = 1000.0;
	config.peak_ratio_threshold = numeric_limits<double>::infinity();
	assertInvalidArgument([&] {
		gps::acquireGpsL1Ca(shortBlock.data(), shortBlock.size(), 0, config);
	});
}

} // namespace

int main()
{
	testReferenceCodes();
	testPositiveAndNegativeDoppler();
	testOffGridDopplerAndWraparound();
	testNoiseAndNoSignal();
	testMultipleSatellitesAndNavigationBitTransition();
	testValidationAndShortBlocks();
	cout << "GPS L1 C/A acquisition tests passed\n";
}