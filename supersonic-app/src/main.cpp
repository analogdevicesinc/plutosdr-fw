#include "gps_l1ca_acquisition.hpp"
#include "tracking_command.hpp"

#include <iio.h>

#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <vector>

using namespace std;

namespace {

constexpr size_t kScansPerBuffer = 16384;
volatile sig_atomic_t stopRequested = 0;

using gps::IqSample;

struct IioResources {
  iio_context *context = nullptr;
  iio_channel *iChannel = nullptr;
  iio_channel *qChannel = nullptr;
  iio_buffer *buffer = nullptr;

  ~IioResources() {
    if (buffer)
      iio_buffer_destroy(buffer);
    if (iChannel)
      iio_channel_disable(iChannel);
    if (qChannel)
      iio_channel_disable(qChannel);
    if (context)
      iio_context_destroy(context);
  }
};

void handleSignal(int) { stopRequested = 1; }

void reportIioError(const char *operation, int error) {
  char message[128] = {};
  iio_strerror(error, message, sizeof(message));
  cerr << operation << ": " << message << " (" << error << ")\n";
}

bool checkSampleFormat(const char *name, const iio_channel *channel) {
  const iio_data_format *format = iio_channel_get_data_format(channel);
  if (!format) {
    cerr << "Missing data format for " << name << '\n';
    return false;
  }

  cout << name << ": scan index " << iio_channel_get_index(channel) << ", "
       << (format->is_signed ? "signed" : "unsigned") << ' ' << format->bits
       << '/' << format->length << " bits, shift " << format->shift << ", "
       << (format->is_be ? "big-endian" : "native/little-endian") << '\n';

  if (!format->is_signed || format->bits != 12 || format->length != 16 ||
      format->shift != 0 || format->repeat != 1) {
    cerr << "Unexpected " << name
         << " format; expected signed 12-bit samples in 16-bit storage\n";
    return false;
  }

  return true;
}

bool readRxSampleRate(iio_device *rxDevice, double &sampleRateHz) {
  iio_channel *rxChannel = iio_device_find_channel(rxDevice, "voltage0", false);
  if (!rxChannel) {
    cerr << "IIO RX channel voltage0 was not found on cf-ad9361-lpc\n";
    return false;
  }
  long long rate = 0;
  const ssize_t ret =
      iio_channel_attr_read_longlong(rxChannel, "sampling_frequency", &rate);
  if (ret < 0 || rate <= 0) {
    if (ret < 0)
      reportIioError("Could not read RX sampling_frequency",
                     static_cast<int>(ret));
    else
      cerr << "IIO returned an invalid RX sampling_frequency\n";
    return false;
  }
  sampleRateHz = static_cast<double>(rate);
  return true;
}

bool acquireAndReportWindow(const vector<IqSample> &samples,
                            uint64_t firstSampleIndex,
                            optional<uint64_t> hardwareSampleIndex,
                            const gps::AcquisitionConfig &config,
                            gps::TrackingCommandSink &tracking,
                            uint32_t &reportedPrnMask) {
  vector<gps::AcquisitionResult> results;
  try {
    results = gps::acquireGpsL1Ca(samples.data(), samples.size(),
                                  firstSampleIndex, config);
  } catch (const exception &error) {
    cerr << "GPS L1 C/A acquisition failed: " << error.what() << '\n';
    return false;
  }

  const gps::TrackingSubmitResult trackerUpdate = tracking.service();
  if (trackerUpdate == gps::TrackingSubmitResult::Allocated)
    cout << "Tracking channel allocation confirmed\n";
  else if (trackerUpdate == gps::TrackingSubmitResult::Rejected)
    cerr << "Tracker rejected the pending acquisition command\n";
  else if (trackerUpdate == gps::TrackingSubmitResult::ProtocolError)
    cerr << "Tracking mailbox response protocol error\n";

  bool detectedAny = false;
  for (const gps::AcquisitionResult &result : results) {
    if (!result.detected)
      continue;
    detectedAny = true;
    const uint32_t prnBit = uint32_t{1} << (result.prn - 1);
    const gps::TrackingSubmitResult trackingResult =
        tracking.submit(result, hardwareSampleIndex);
    if ((reportedPrnMask & prnBit) == 0 ||
        trackingResult == gps::TrackingSubmitResult::Queued ||
        trackingResult == gps::TrackingSubmitResult::Rejected) {
      cout << "Sample " << firstSampleIndex << ", PRN " << result.prn
           << " acquired: Doppler " << result.doppler_hz << " Hz, code phase "
           << result.code_phase_chips << " chips, peak ratio "
           << result.peak_ratio << "; tracker "
           << (trackingResult == gps::TrackingSubmitResult::Queued
                   ? "command queued"
                   : trackingResult == gps::TrackingSubmitResult::AlreadyActive
                         ? "already active"
                         : trackingResult == gps::TrackingSubmitResult::MissingSampleEpoch
                               ? "deferred: no hardware sample epoch"
                               : trackingResult == gps::TrackingSubmitResult::Unavailable
                                     ? "unavailable"
                                     : trackingResult == gps::TrackingSubmitResult::Rejected
                                           ? "rejected"
                                           : trackingResult == gps::TrackingSubmitResult::Busy
                                                 ? "busy"
                                                 : "pending")
           << '\n';
      reportedPrnMask |= prnBit;
    }
  }
  if (!detectedAny && firstSampleIndex == 0)
    cout << "No GPS L1 C/A PRNs detected in initial window\n";
  return true;
}

} // namespace

int main() {
  struct sigaction action{};
  action.sa_handler = handleSignal;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, nullptr) != 0 ||
      sigaction(SIGTERM, &action, nullptr) != 0) {
    cerr << "Could not install signal handlers: " << strerror(errno) << '\n';
    return 1;
  }

  IioResources iio;
  iio.context = iio_create_local_context();
  if (!iio.context) {
    cerr << "Could not create local IIO context: " << strerror(errno) << '\n';
    return 1;
  }

  iio_device *rxDevice = iio_context_find_device(iio.context, "cf-ad9361-lpc");
  if (!rxDevice) {
    cerr << "IIO capture device cf-ad9361-lpc was not found\n";
    return 1;
  }

  gps::AcquisitionConfig acquisitionConfig;
  if (!readRxSampleRate(rxDevice, acquisitionConfig.sample_rate_hz))
    return 1;
  unique_ptr<gps::TrackingCommandSink> tracking =
      gps::createTrackingCommandSink(acquisitionConfig.sample_rate_hz);
  const double samplesPerMillisecond =
      acquisitionConfig.sample_rate_hz * gps::kGpsL1CaCodePeriodSeconds;
  const double roundedSamplesPerMillisecond = round(samplesPerMillisecond);
  if (roundedSamplesPerMillisecond < 1.0 ||
      abs(samplesPerMillisecond - roundedSamplesPerMillisecond) > 1e-9) {
    cerr << "Unsupported RX sample rate: " << acquisitionConfig.sample_rate_hz
         << " Hz does not produce an integer number of samples per "
            "millisecond\n";
    return 1;
  }
  if (roundedSamplesPerMillisecond >
      static_cast<double>(numeric_limits<size_t>::max() / 2)) {
    cerr << "RX sample rate is too high for a two-millisecond acquisition "
            "block\n";
    return 1;
  }
  const size_t samplesPerCode =
      static_cast<size_t>(roundedSamplesPerMillisecond);
  const size_t requiredSamples = 2 * samplesPerCode;
  vector<IqSample> acquisitionSamples;
  acquisitionSamples.reserve(requiredSamples);

  // On this Pluto design, voltage0 and voltage1 are RX0 I and Q respectively.
  iio.iChannel = iio_device_find_channel(rxDevice, "voltage0", false);
  iio.qChannel = iio_device_find_channel(rxDevice, "voltage1", false);
  if (!iio.iChannel || !iio.qChannel) {
    cerr << "Could not find RX I/Q channels voltage0 and voltage1\n";
    return 1;
  }
  if (!checkSampleFormat("RX I", iio.iChannel) ||
      !checkSampleFormat("RX Q", iio.qChannel))
    return 1;

  iio_channel_enable(iio.iChannel);
  iio_channel_enable(iio.qChannel);

  const ssize_t scanSize = iio_device_get_sample_size(rxDevice);
  if (scanSize <= 0) {
    if (scanSize < 0)
      reportIioError("Could not determine IIO scan size", scanSize);
    else
      cerr << "IIO reported an empty scan size\n";
    return 1;
  }

  iio.buffer = iio_device_create_buffer(rxDevice, kScansPerBuffer, false);
  if (!iio.buffer) {
    cerr << "Could not create RX buffer: " << strerror(errno) << '\n';
    return 1;
  }
  int ret = iio_buffer_set_blocking_mode(iio.buffer, true);
  if (ret < 0) {
    reportIioError("Could not enable blocking buffer mode", ret);
    return 1;
  }

  const ptrdiff_t step = iio_buffer_step(iio.buffer);
  if (step <= 0) {
    cerr << "IIO reported an invalid buffer scan stride\n";
    return 1;
  }

  cout << "Capturing from cf-ad9361-lpc at " << acquisitionConfig.sample_rate_hz
       << " samples/s: " << kScansPerBuffer << " I/Q scans per buffer ("
       << kScansPerBuffer * scanSize << " bytes per refill)\n";
  cout << "Continuous acquisition in contiguous 2 ms windows; press Ctrl+C to stop\n";

  uint64_t totalSamples = 0;
  uint64_t refillErrors = 0;
  uint64_t windowsProcessed = 0;
  uint64_t blockStartSampleIndex = 0;
  bool acquisitionFailed = false;
  uint32_t reportedPrnMask = 0;

  while (!stopRequested && refillErrors == 0 && !acquisitionFailed) {
    const ssize_t bytesRead = iio_buffer_refill(iio.buffer);
    if (bytesRead < 0) {
      if (stopRequested && bytesRead == -EINTR)
        break;
      ++refillErrors;
      reportIioError("RX buffer refill failed", static_cast<int>(bytesRead));
      break;
    }
    if (bytesRead == 0)
      continue;
    if (bytesRead % scanSize != 0) {
      ++refillErrors;
      cerr << "RX refill returned a partial I/Q scan (" << bytesRead
           << " bytes; scan size " << scanSize << ")\n";
      break;
    }

    const size_t scansRead = static_cast<size_t>(bytesRead / scanSize);
    const char *iData =
        static_cast<const char *>(iio_buffer_first(iio.buffer, iio.iChannel));
    const char *qData =
        static_cast<const char *>(iio_buffer_first(iio.buffer, iio.qChannel));
    const char *bufferEnd =
        static_cast<const char *>(iio_buffer_end(iio.buffer));
    if (!iData || !qData || iData >= bufferEnd || qData >= bufferEnd) {
      ++refillErrors;
      cerr << "RX buffer did not contain both enabled channels\n";
      break;
    }

    for (size_t scan = 0;
         scan < scansRead && iData < bufferEnd && qData < bufferEnd &&
         !stopRequested;
         ++scan, iData += step, qData += step) {
      IqSample sample{};
      iio_channel_convert(iio.iChannel, &sample.i, iData);
      iio_channel_convert(iio.qChannel, &sample.q, qData);
      if (acquisitionSamples.empty())
        blockStartSampleIndex = totalSamples;
      acquisitionSamples.push_back(sample);
      ++totalSamples;

      if (acquisitionSamples.size() == requiredSamples) {
        // The current IIO buffer has no verified hardware sample-counter metadata.
        const optional<uint64_t> hardwareSampleIndex = nullopt;
        if (!acquireAndReportWindow(acquisitionSamples, blockStartSampleIndex,
                  hardwareSampleIndex, acquisitionConfig,
                  *tracking, reportedPrnMask)) {
          acquisitionFailed = true;
          break;
        }
        ++windowsProcessed;
        acquisitionSamples.clear();
      }
    }
  }

  if (!acquisitionSamples.empty())
    cerr << "Discarding incomplete final acquisition window: "
         << acquisitionSamples.size() << " of " << requiredSamples
         << " samples\n";
  cout << "Capture stopped after " << windowsProcessed
       << " acquisition windows and " << totalSamples
       << " samples; refill errors: " << refillErrors << '\n';

  // TODO: consume RTL tracking status and allow reacquisition after lock loss.

  return refillErrors == 0 && !acquisitionFailed ? 0 : 1;
}
