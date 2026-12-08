#include "tracking_command.hpp"

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>

using namespace std;

namespace {

constexpr uint32_t kDeviceId = 0x4754524B;
constexpr uint32_t kAbiVersion = 2;
constexpr uint32_t kStatusReady = 1U << 0;
constexpr uint32_t kStatusPending = 1U << 1;
constexpr uint32_t kStatusResponseValid = 1U << 2;
constexpr uint32_t kStatusCounterValid = 1U << 3;
constexpr uint32_t kResponseAllocated = 1;
constexpr uint32_t kResponseNoChannel = 2;
constexpr size_t kRegisterCount = 0x5C / sizeof(uint32_t);

class FakeRegisterIo final : public gps::TrackingRegisterIo {
public:
  FakeRegisterIo(uint32_t abiVersion = kAbiVersion,
                 size_t mapSize = 0x1000) : mapSize_(mapSize) {
    registers_[0x00 / 4] = kDeviceId;
    registers_[0x04 / 4] = abiVersion;
    registers_[0x08 / 4] = kStatusReady;
  }

  size_t mappedBytes() const override { return mapSize_; }

  uint32_t read32(uint32_t offset) override {
    assert(offset % sizeof(uint32_t) == 0);
    assert(offset / sizeof(uint32_t) < registers_.size());
    return registers_[offset / sizeof(uint32_t)];
  }

  void write32(uint32_t offset, uint32_t value) override {
    assert(offset % sizeof(uint32_t) == 0);
    assert(offset / sizeof(uint32_t) < registers_.size());
    registers_[offset / sizeof(uint32_t)] = value;
    switch (offset) {
    case 0x34:
      ++commitCount;
      registers_[0x08 / 4] &= ~kStatusReady;
      registers_[0x08 / 4] |= kStatusPending;
      break;
    case 0x40:
      registers_[0x08 / 4] &= ~kStatusResponseValid;
      registers_[0x08 / 4] |= kStatusReady;
      break;
    case 0x4C:
      registers_[0x08 / 4] |= kStatusCounterValid;
      break;
    case 0x58:
      registers_[0x08 / 4] &= ~kStatusCounterValid;
      break;
    default:
      break;
    }
  }

  void setCounter(uint64_t sampleIndex) {
    registers_[0x50 / 4] = static_cast<uint32_t>(sampleIndex);
    registers_[0x54 / 4] = static_cast<uint32_t>(sampleIndex >> 32);
  }

  void completeCommand(uint32_t responseStatus) {
    const uint32_t sequence = registers_[0x10 / 4];
    const uint32_t prn = registers_[0x14 / 4];
    registers_[0x38 / 4] = sequence;
    registers_[0x3C / 4] = responseStatus;
    registers_[0x08 / 4] &= ~kStatusPending;
    registers_[0x08 / 4] |= kStatusResponseValid;
    if (responseStatus == kResponseAllocated)
      registers_[0x0C / 4] |= uint32_t{1} << (prn - 1);
  }

  unsigned commitCount = 0;

private:
  array<uint32_t, kRegisterCount> registers_{};
  size_t mapSize_;
};

gps::AcquisitionResult detectedResult(unsigned prn = 3) {
  gps::AcquisitionResult result{};
  result.prn = prn;
  result.detected = true;
  result.doppler_hz = -1200.0;
  result.code_phase_chips = 75.5;
  result.peak_ratio = 3.25;
  return result;
}

void testDisabledSinkDoesNotBlockAcquisition() {
  gps::DisabledTrackingCommandSink sink;
  assert(!sink.available());
  assert(sink.submit(detectedResult(), 1000) ==
         gps::TrackingSubmitResult::Unavailable);
}

void testMissingUioDiscoveryFallsBack() {
  setenv("GNSS_TRACKING_UIO", "/dev/uio_tracking_test_missing", 1);
  auto sink = gps::createTrackingCommandSink(1023000.0);
  unsetenv("GNSS_TRACKING_UIO");
  assert(!sink->available());
  assert(sink->submit(detectedResult(), 1000) ==
         gps::TrackingSubmitResult::Unavailable);
}

void testInvalidAbiDisablesMailbox() {
  auto registers = make_unique<FakeRegisterIo>(kAbiVersion + 1);
  gps::TrackingMailboxSink sink(move(registers), 1023000.0);
  assert(!sink.available());
  assert(sink.submit(detectedResult(), 1000) ==
         gps::TrackingSubmitResult::Unavailable);
}

void testShortMappingDisablesMailbox() {
  auto registers = make_unique<FakeRegisterIo>(kAbiVersion, 0x40);
  gps::TrackingMailboxSink sink(move(registers), 1023000.0);
  assert(!sink.available());
  assert(sink.submit(detectedResult(), 1000) ==
         gps::TrackingSubmitResult::Unavailable);
}

void testMissingHardwareEpochDefersCommand() {
  auto registers = make_unique<FakeRegisterIo>();
  FakeRegisterIo *fake = registers.get();
  gps::TrackingMailboxSink sink(move(registers), 1023000.0);
  assert(sink.available());
  assert(sink.submit(detectedResult(), nullopt) ==
         gps::TrackingSubmitResult::MissingSampleEpoch);
  assert(fake->commitCount == 0);
}

void testCommandSubmissionAndAllocationResponse() {
  auto registers = make_unique<FakeRegisterIo>();
  FakeRegisterIo *fake = registers.get();
  fake->setCounter(500000);
  gps::TrackingMailboxSink sink(move(registers), 1023000.0, 0.1);
  assert(sink.available());

  const auto result = detectedResult();
  assert(sink.submit(result, 100000) == gps::TrackingSubmitResult::Queued);
  assert(fake->commitCount == 1);
  assert(fake->read32(0x10) == 1);
  assert(fake->read32(0x14) == result.prn);
  assert(static_cast<int32_t>(fake->read32(0x18)) == -1200 * 65536);
  assert(fake->read32(0x1C) == static_cast<uint32_t>(75.5 * 65536.0));
  assert(fake->read32(0x20) == 100000);
  assert(fake->read32(0x28) == 602300);
  assert(fake->read32(0x30) == static_cast<uint32_t>(3.25 * 65536.0));

  fake->completeCommand(kResponseAllocated);
  assert(sink.service() == gps::TrackingSubmitResult::Allocated);
  assert(sink.submit(result, 100000) == gps::TrackingSubmitResult::AlreadyActive);
  assert(fake->commitCount == 1);
  assert(fake->read32(0x40) == 1);
}

void testRejectedCommandCanBeRetried() {
  auto registers = make_unique<FakeRegisterIo>(kAbiVersion);
  FakeRegisterIo *fake = registers.get();
  fake->setCounter(500000);
  gps::TrackingMailboxSink sink(move(registers), 1023000.0, 0.1);

  const auto result = detectedResult(4);
  assert(sink.submit(result, 100000) == gps::TrackingSubmitResult::Queued);
  fake->completeCommand(kResponseNoChannel);
  assert(sink.service() == gps::TrackingSubmitResult::Rejected);
  assert(fake->commitCount == 1);
  assert(sink.submit(result, 100000) == gps::TrackingSubmitResult::Queued);
  assert(fake->commitCount == 2);
}

} // namespace

int main() {
  testDisabledSinkDoesNotBlockAcquisition();
  testMissingUioDiscoveryFallsBack();
  testInvalidAbiDisablesMailbox();
  testShortMappingDisablesMailbox();
  testMissingHardwareEpochDefersCommand();
  testCommandSubmissionAndAllocationResponse();
  testRejectedCommandCanBeRetried();
}
